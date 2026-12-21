/*
Copyright (c) 2008-2018
	Lars-Dominik Braun <lars@6xq.net>

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/

/* receive/play audio stream.
 *
 * There are three threads involved here:
 * Download thread (see buffer.c)
 * 		Fetches the entire song into memory
 * BarPlayerThread
 * 		Sets up the stream and decodes the data into a ffmpeg buffersrc
 * BarAoPlayThread
 * 		Reads data from the filter chain’s sink and hands it over to libao for
 * 		playback.
 * 
 */

#include "config.h"

#include <unistd.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <fcntl.h>
#include <limits.h>
#include <assert.h>
#include <inttypes.h>
#include <arpa/inet.h>
#include <sys/stat.h>

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#ifdef HAVE_LIBAVFILTER_AVCODEC_H
/* required by ffmpeg1.2 for avfilter_copy_buf_props */
#include <libavfilter/avcodec.h>
#endif
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/frame.h>

#include "player.h"
#include "debug.h"
#include "ui.h"
#include "ui_types.h"

/* default sample format */
const enum AVSampleFormat avformat = AV_SAMPLE_FMT_S16;

static void printError (const BarSettings_t * const settings,
		const char * const msg, int ret) {
	char avmsg[128];
	av_strerror (ret, avmsg, sizeof (avmsg));
	BarUiMsg (settings, MSG_ERR, "%s (%s)\n", msg, avmsg);
}

/*	global initialization
 */
void BarPlayerInit (player_t * const p, const BarSettings_t * const settings) {
	ao_initialize ();
	av_log_set_level (AV_LOG_FATAL);
#ifdef HAVE_AV_REGISTER_ALL
	av_register_all ();
#endif
#ifdef HAVE_AVFILTER_REGISTER_ALL
	avfilter_register_all ();
#endif
#ifdef HAVE_AVFORMAT_NETWORK_INIT
	avformat_network_init ();
#endif

	pthread_mutex_init (&p->lock, NULL);
	pthread_cond_init (&p->cond, NULL);
	pthread_mutex_init (&p->aoplayLock, NULL);
	pthread_cond_init (&p->aoplayCond, NULL);
	BarPlayerReset (p);
	p->settings = settings;
}

void BarPlayerDestroy (player_t * const p) {
	pthread_cond_destroy (&p->cond);
	pthread_mutex_destroy (&p->lock);
	pthread_cond_destroy (&p->aoplayCond);
	pthread_mutex_destroy (&p->aoplayLock);

#ifdef HAVE_AVFORMAT_NETWORK_INIT
	avformat_network_deinit ();
#endif
	ao_shutdown ();
}

void BarPlayerReset (player_t * const p) {
	p->doQuit = false;
	p->doPause = false;
	p->songDuration = 0;
	p->songPlayed = 0;
	p->seekTo = -1;
	p->generation = 0;
	p->prebuffer = false;
	p->starving = false;
	p->aoDone = false;
	p->mode = PLAYER_DEAD;
	p->format[0] = '\0';
	p->buffer = NULL;
	p->fvolume = NULL;
	p->fgraph = NULL;
	p->fctx = NULL;
	p->st = NULL;
	p->cctx = NULL;
	p->fbufsink = NULL;
	p->fabuf = NULL;
	p->streamIdx = -1;
	p->lastTimestamp = 0;
	p->interrupted = 0;
	p->aoDev = NULL;
}

/*	Update volume filter; aoplayLock must be held
 */
static void setVolume (player_t * const player) {
	assert (player != NULL);

	if (player->fgraph == NULL) {
		return;
	}

	int ret;
#ifdef HAVE_AVFILTER_GRAPH_SEND_COMMAND
	/* ffmpeg and libav disagree on the type of this option (string vs. double)
	 * -> print to string and let them parse it again */
	char strbuf[16];
	snprintf (strbuf, sizeof (strbuf), "%fdB",
			player->settings->volume + (player->gain * player->settings->gainMul));
	assert (player->fgraph != NULL);
	if ((ret = avfilter_graph_send_command (player->fgraph, "volume", "volume",
					strbuf, NULL, 0, 0)) < 0) {
#else
	/* convert from decibel */
	const double volume = pow (10, (player->settings->volume + (player->gain * player->settings->gainMul)) / 20);
	/* libav does not provide other means to set this right now. it might not
	 * even work everywhere. */
	assert (player->fvolume != NULL);
	if ((ret = av_opt_set_double (player->fvolume->priv, "volume", volume,
			0)) != 0) {
#endif
		printError (player->settings, "Cannot set volume", ret);
	}
}

void BarPlayerSetVolume (player_t * const player) {
	assert (player != NULL);

	if (BarPlayerGetMode (player) != PLAYER_PLAYING) {
		return;
	}

	/* the filter graph is replaced when seeking */
	pthread_mutex_lock (&player->aoplayLock);
	setVolume (player);
	pthread_mutex_unlock (&player->aoplayLock);
}

#define softfail(msg) \
	printError (player->settings, msg, ret); \
	return false;

static bool shouldQuit (player_t * const player);
static bool shouldSeek (player_t * const player);

/*	buffer callback for blocking functions, returns true to abort function
 */
static bool intCb (void * const data) {
	player_t * const player = data;
	assert (player != NULL);
	if (player->interrupted > 1) {
		/* got a sigint multiple times, quit pianobar (handled by main.c). */
		pthread_mutex_lock (&player->lock);
		player->doQuit = true;
		pthread_mutex_unlock (&player->lock);
		return true;
	} else if (player->interrupted != 0) {
		/* the request is retried with the same player context */
		player->interrupted = 0;
		return true;
	} else {
		return shouldQuit (player) || shouldSeek (player);
	}
}

static bool openStream (player_t * const player) {
	assert (player != NULL);
	/* no leak? */
	assert (player->fctx == NULL);

	int ret;

	/* start download */
	assert (player->url != NULL);
	assert (player->buffer == NULL);
	BarBuffer_t * const buffer = BarBufferCreate (player->url,
			player->settings->timeout, player->settings->maxRetry, intCb,
			player);
	pthread_mutex_lock (&player->lock);
	player->buffer = buffer;
	pthread_mutex_unlock (&player->lock);
	if (buffer == NULL) {
		ret = AVERROR (ENOMEM);
		softfail ("Unable to start download");
	}

	/* stream setup */
	player->fctx = avformat_alloc_context ();
	player->fctx->pb = buffer->avio;

	if ((ret = avformat_open_input (&player->fctx, player->url, NULL, NULL)) < 0) {
		if (shouldQuit (player)) {
			return false;
		}
		softfail ("Unable to open audio file");
	}

	if ((ret = avformat_find_stream_info (player->fctx, NULL)) < 0) {
		if (shouldQuit (player)) {
			return false;
		}
		softfail ("find_stream_info");
	}

	/* ignore all streams, undone for audio stream below */
	for (size_t i = 0; i < player->fctx->nb_streams; i++) {
		player->fctx->streams[i]->discard = AVDISCARD_ALL;
	}

	player->streamIdx = av_find_best_stream (player->fctx, AVMEDIA_TYPE_AUDIO,
			-1, -1, NULL, 0);
	if (player->streamIdx < 0) {
		softfail ("find_best_stream");
	}

	player->st = player->fctx->streams[player->streamIdx];
	player->st->discard = AVDISCARD_DEFAULT;

	/* decoder setup */
	if ((player->cctx = avcodec_alloc_context3 (NULL)) == NULL) {
		softfail ("avcodec_alloc_context3");
	}
	const AVCodecParameters * const cp = player->st->codecpar;
	if ((ret = avcodec_parameters_to_context (player->cctx, cp)) < 0) {
		softfail ("avcodec_parameters_to_context");
	}

	const AVCodec * const decoder = avcodec_find_decoder (cp->codec_id);
	if (decoder == NULL) {
		softfail ("find_decoder");
	}

	if ((ret = avcodec_open2 (player->cctx, decoder, NULL)) < 0) {
		softfail ("codec_open2");
	}

	if (player->lastTimestamp > 0) {
		av_seek_frame (player->fctx, player->streamIdx, player->lastTimestamp, 0);
	}

	const unsigned int songDuration = av_q2d (player->st->time_base) *
			(double) player->st->duration;
	pthread_mutex_lock (&player->lock);
	player->songPlayed = 0;
	player->songDuration = songDuration;
	pthread_mutex_unlock (&player->lock);

	return true;
}

/*	Get output sample rate. Default to stream sample rate
 */
static int getSampleRate (const player_t * const player) {
	AVCodecParameters const * const cp = player->st->codecpar;
	return player->settings->sampleRate == 0 ?
			cp->sample_rate :
			player->settings->sampleRate;
}

/*	setup filter chain
 */
static bool openFilter (player_t * const player) {
	/* filter setup */
	char strbuf[256];
	int ret = 0;
	AVCodecParameters * const cp = player->st->codecpar;

	if ((player->fgraph = avfilter_graph_alloc ()) == NULL) {
		softfail ("graph_alloc");
	}

	/* abuffer */
	AVRational time_base = player->st->time_base;

	char channelLayout[128];
	av_channel_layout_describe(&player->cctx->ch_layout, channelLayout, sizeof(channelLayout));
	snprintf (strbuf, sizeof (strbuf),
			"time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
			time_base.num, time_base.den, cp->sample_rate,
			av_get_sample_fmt_name (player->cctx->sample_fmt),
			channelLayout);
	if ((ret = avfilter_graph_create_filter (&player->fabuf,
			avfilter_get_by_name ("abuffer"), "source", strbuf, NULL,
			player->fgraph)) < 0) {
		softfail ("create_filter abuffer");
	}

	/* volume */
	if ((ret = avfilter_graph_create_filter (&player->fvolume,
			avfilter_get_by_name ("volume"), "volume", "0dB", NULL,
			player->fgraph)) < 0) {
		softfail ("create_filter volume");
	}

	/* aformat: convert float samples into something more usable */
	AVFilterContext *fafmt = NULL;
	snprintf (strbuf, sizeof (strbuf), "sample_fmts=%s:sample_rates=%d",
			av_get_sample_fmt_name (avformat), getSampleRate (player));
	if ((ret = avfilter_graph_create_filter (&fafmt,
					avfilter_get_by_name ("aformat"), "format", strbuf, NULL,
					player->fgraph)) < 0) {
		softfail ("create_filter aformat");
	}

	/* abuffersink */
	if ((ret = avfilter_graph_create_filter (&player->fbufsink,
			avfilter_get_by_name ("abuffersink"), "sink", NULL, NULL,
			player->fgraph)) < 0) {
		softfail ("create_filter abuffersink");
	}

	/* connect filter: abuffer -> volume -> aformat -> abuffersink */
	if (avfilter_link (player->fabuf, 0, player->fvolume, 0) != 0 ||
			avfilter_link (player->fvolume, 0, fafmt, 0) != 0 ||
			avfilter_link (fafmt, 0, player->fbufsink, 0) != 0) {
		softfail ("filter_link");
	}

	if ((ret = avfilter_graph_config (player->fgraph, NULL)) < 0) {
		softfail ("graph_config");
	}

	return true;
}

/*	setup libao
 */
static bool openDevice (player_t * const player) {
	const AVCodecParameters * const cp = player->st->codecpar;

	ao_sample_format aoFmt;
	memset (&aoFmt, 0, sizeof (aoFmt));
	aoFmt.bits = av_get_bytes_per_sample (avformat) * 8;
	assert (aoFmt.bits > 0);
	aoFmt.channels = cp->ch_layout.nb_channels;
	aoFmt.rate = getSampleRate (player);
	aoFmt.byte_format = AO_FMT_NATIVE;

	int driver = -1;
	if (player->settings->audioPipe) {
		// using audio pipe
		struct stat st;
		if (stat (player->settings->audioPipe, &st)) {
			BarUiMsg (player->settings, MSG_ERR, "Cannot stat audio pipe file.\n");
			return false;
		}
		if (!S_ISFIFO (st.st_mode)) {
			BarUiMsg (player->settings, MSG_ERR, "File is not a pipe, error.\n");
			return false;
		}
		driver = ao_driver_id ("raw");
		if ((player->aoDev = ao_open_file(driver, player->settings->audioPipe, 1, &aoFmt, NULL)) == NULL) {
			BarUiMsg (player->settings, MSG_ERR, "Cannot open audio pipe file.\n");
			return false;
		}
	} else {
		// use driver from libao configuration
		driver = ao_default_driver_id ();
		if ((player->aoDev = ao_open_live (driver, &aoFmt, NULL)) == NULL) {
			BarUiMsg (player->settings, MSG_ERR, "Cannot open audio device.\n");
			return false;
		}
	}

	return true;
}

/*	Operating on shared variables and must be protected by mutex
 */

static bool shouldQuit (player_t * const player) {
	pthread_mutex_lock (&player->lock);
	const bool ret = player->doQuit;
	pthread_mutex_unlock (&player->lock);
	return ret;
}

/*	Is there a seek request? Ignored while (re-)opening the stream.
 */
static bool shouldSeek (player_t * const player) {
	pthread_mutex_lock (&player->lock);
	const bool ret = player->seekTo >= 0 && player->mode == PLAYER_PLAYING;
	pthread_mutex_unlock (&player->lock);
	return ret;
}

static void changeMode (player_t * const player, unsigned int mode) {
	pthread_mutex_lock (&player->lock);
	player->mode = mode;
	pthread_mutex_unlock (&player->lock);
}

BarPlayerMode BarPlayerGetMode (player_t * const player) {
	pthread_mutex_lock (&player->lock);
	const BarPlayerMode ret = player->mode;
	pthread_mutex_unlock (&player->lock);
	return ret;
}

/*	Request playback from a different position. If it has not been downloaded
 *	yet playback continues as soon as it is.
 *	@param position in seconds
 *	@param position is relative to the current one
 *	@return false if there is nothing to seek in
 */
bool BarPlayerSeek (player_t * const player, int64_t position,
		const bool relative) {
	assert (player != NULL);

	pthread_mutex_lock (&player->lock);
	const bool ret = player->mode == PLAYER_PLAYING && !player->doQuit &&
			player->songDuration > 0;
	if (ret) {
		if (relative) {
			position += player->seekTo >= 0 ? player->seekTo :
					player->songPlayed;
		}
		/* the end of the song must be reached by playing it */
		const int64_t last = (int64_t) player->songDuration - 1;
		if (position > last) {
			position = last;
		}
		if (position < 0) {
			position = 0;
		}
		player->seekTo = position;
	}
	pthread_mutex_unlock (&player->lock);

	if (ret) {
		/* wake up decoder */
		pthread_mutex_lock (&player->aoplayLock);
		pthread_cond_broadcast (&player->aoplayCond);
		pthread_mutex_unlock (&player->aoplayLock);
	}
	return ret;
}

/*	Get playback position, song duration and the position up to which the song
 *	has been downloaded in seconds. The latter is an estimate, but not larger
 *	than the current position if and only if playback is waiting for data.
 */
void BarPlayerGetTime (player_t * const player, unsigned int * const played,
		unsigned int * const duration, unsigned int * const buffered) {
	assert (player != NULL);

	pthread_mutex_lock (&player->aoplayLock);
	bool waiting = player->prebuffer || player->starving;
	pthread_mutex_lock (&player->lock);
	if (player->seekTo >= 0) {
		*played = player->seekTo;
		waiting = true;
	} else {
		*played = player->songPlayed;
	}
	*duration = player->songDuration;
	const double progress = player->buffer != NULL ?
			BarBufferGetProgress (player->buffer) : 0;
	pthread_mutex_unlock (&player->lock);
	pthread_mutex_unlock (&player->aoplayLock);

	*buffered = progress * *duration;
	if (progress >= 1) {
		/* everything is there, never waits for long */
		*buffered = *duration;
	} else if (waiting && *buffered > *played) {
		*buffered = *played;
	} else if (!waiting && *buffered <= *played) {
		*buffered = *played + 1;
	}
}

/*	Get codec, bitrate, sample rate and channels of the current song, separated
 *	by comma. Empty if they are not known yet.
 */
void BarPlayerGetFormat (player_t * const player, char * const ret,
		const size_t size) {
	assert (player != NULL);

	pthread_mutex_lock (&player->lock);
	snprintf (ret, size, "%s", player->format);
	pthread_mutex_unlock (&player->lock);
}

/*	Describe the audio stream. The file may claim something else than what the
 *	decoder finds, so this needs a decoded frame.
 */
static void setFormat (player_t * const player, const AVFrame * const frame) {
	const AVCodecContext * const cctx = player->cctx;
	const char *codec = NULL;
	char name[24], bitrate[24] = "", channels[24];

	if (cctx->codec_id == AV_CODEC_ID_AAC) {
		/* HE-AAC or HE-AACv2, the others are just AAC */
		codec = avcodec_profile_name (cctx->codec_id, cctx->profile);
		if (codec == NULL || strncmp (codec, "HE-", 3) != 0) {
			codec = "AAC";
		}
	} else {
		codec = avcodec_get_name (cctx->codec_id);
	}
	snprintf (name, sizeof (name), "%s", codec);
	if (cctx->codec_id == AV_CODEC_ID_MP3) {
		strcpy (name, "MP3");
	}

	int64_t bps = player->st->codecpar->bit_rate;
	if (bps <= 0) {
		bps = player->fctx->bit_rate;
	}
	if (bps > 0) {
		snprintf (bitrate, sizeof (bitrate), ", %i kbps",
				(int) ((bps + 500) / 1000));
	}

	switch (frame->ch_layout.nb_channels) {
		case 1:
			strcpy (channels, "mono");
			break;

		case 2:
			strcpy (channels, "stereo");
			break;

		default:
			snprintf (channels, sizeof (channels), "%i channels",
					frame->ch_layout.nb_channels);
			break;
	}

	pthread_mutex_lock (&player->lock);
	snprintf (player->format, sizeof (player->format), "%s%s, %g kHz, %s", name,
			bitrate, frame->sample_rate / 1000.0, channels);
	pthread_mutex_unlock (&player->lock);
}

/*	Handle seek request, must be called by decoder thread
 *	@return 0, 1 if playback is finished already or av error code
 */
static int seek (player_t * const player) {
	const double timeBase = av_q2d (player->st->time_base);

	/* drop everything the ao thread did not play yet */
	pthread_mutex_lock (&player->aoplayLock);
	pthread_mutex_lock (&player->lock);
	const int64_t position = player->seekTo;
	assert (position >= 0);
	const int64_t timestamp = position / timeBase;
	player->seekTo = -1;
	if (player->aoDone) {
		pthread_mutex_unlock (&player->lock);
		pthread_mutex_unlock (&player->aoplayLock);
		return 1;
	}
	player->songPlayed = position;
	player->lastTimestamp = timestamp;
	++player->generation;
	pthread_mutex_unlock (&player->lock);
	player->prebuffer = true;

	/* there is no way to flush a filter graph */
	avfilter_graph_free (&player->fgraph);
	const bool ret = openFilter (player);
	if (ret) {
		setVolume (player);
	}
	pthread_mutex_unlock (&player->aoplayLock);
	if (!ret) {
		return AVERROR_EXTERNAL;
	}

	/* reading may have been aborted by this request */
	player->fctx->pb->error = 0;
	player->fctx->pb->eof_reached = 0;
	const int seekRet = av_seek_frame (player->fctx, player->streamIdx,
			timestamp, AVSEEK_FLAG_BACKWARD);
	if (seekRet < 0 && !shouldSeek (player) && !shouldQuit (player)) {
		printError (player->settings, "Cannot seek", seekRet);
	}
	avcodec_flush_buffers (player->cctx);
	debugPrint (DEBUG_AUDIO, "decoder seeked to %"PRIi64"s, code %i\n",
			position, seekRet);
	return 0;
}

/*	Nothing left to decode, tell ao thread
 */
static void sendEof (player_t * const player) {
	pthread_mutex_lock (&player->aoplayLock);
	const int rt = av_buffersrc_add_frame (player->fabuf, NULL);
	assert (rt == 0);
	player->prebuffer = false;
	pthread_cond_broadcast (&player->aoplayCond);
	pthread_mutex_unlock (&player->aoplayLock);
}

/*	decode and play stream. returns 0 or av error code.
 */
static int play (player_t * const player) {
	assert (player != NULL);
	const int64_t minBufferHealth = player->settings->bufferSecs;
	AVCodecContext * const cctx = player->cctx;

	AVPacket *pkt = av_packet_alloc ();
	assert (pkt != NULL);
	pkt->data = NULL;
	pkt->size = 0;

	AVFrame *frame = NULL;
	frame = av_frame_alloc ();
	assert (frame != NULL);
	player->prebuffer = false;
	player->starving = false;
	player->aoDone = false;
	pthread_t aoplaythread;
	pthread_create (&aoplaythread, NULL, BarAoPlayThread, player);
	enum { FILL, DRAIN, DONE } drainMode = FILL;
	int ret = 0;
	bool formatKnown = false;
	const double timeBase = av_q2d (player->st->time_base);
	while (!shouldQuit (player)) {
		if (shouldSeek (player)) {
			const int seekRet = seek (player);
			if (seekRet > 0) {
				break;
			} else if (seekRet < 0) {
				ret = seekRet;
				/* cannot recover, there is no filter graph any more */
				pthread_mutex_lock (&player->lock);
				player->doQuit = true;
				pthread_cond_broadcast (&player->cond);
				pthread_mutex_unlock (&player->lock);
				pthread_mutex_lock (&player->aoplayLock);
				pthread_cond_broadcast (&player->aoplayCond);
				pthread_mutex_unlock (&player->aoplayLock);
				break;
			}
			drainMode = FILL;
		}

		if (drainMode == DONE) {
			/* wait for ao thread, but allow seeking until the very end */
			pthread_mutex_lock (&player->aoplayLock);
			while (!player->aoDone && !shouldSeek (player) &&
					!shouldQuit (player)) {
				pthread_cond_wait (&player->aoplayCond, &player->aoplayLock);
			}
			const bool aoDone = player->aoDone;
			pthread_mutex_unlock (&player->aoplayLock);
			if (aoDone) {
				break;
			}
			continue;
		}

		if (drainMode == FILL) {
			ret = av_read_frame (player->fctx, pkt);
			if (ret < 0 && shouldSeek (player)) {
				/* aborted */
				continue;
			} else if (ret == AVERROR_EOF) {
				/* enter drain mode */
				drainMode = DRAIN;
				avcodec_send_packet (cctx, NULL);
				debugPrint (DEBUG_AUDIO, "decoder entering drain mode after EOF\n");
			} else if (ret < 0) {
				/* error, abort */
				/* mark the EOF, so that BarAoPlayThread can quit*/
				char error[AV_ERROR_MAX_STRING_SIZE];
				if (av_strerror(ret, error, sizeof(error)) < 0) {
					strncpy (error, "(unknown)", sizeof(error)-1);
				}
				debugPrint (DEBUG_AUDIO, "av_read_frame failed with code %i (%s), "
						"sending NULL frame\n", ret, error);
				sendEof (player);
				drainMode = DONE;
				continue;
			} else if (pkt->stream_index != player->streamIdx) {
				/* unused packet */
				av_packet_unref (pkt);
				continue;
			} else {
				/* fill buffer */
				avcodec_send_packet (cctx, pkt);
			}
		}

		while (!shouldQuit (player) && !shouldSeek (player)) {
			ret = avcodec_receive_frame (cctx, frame);
			if (ret == AVERROR_EOF) {
				/* done draining */
				drainMode = DONE;
				/* mark the EOF*/
				debugPrint (DEBUG_AUDIO, "receive_frame got EOF, sending NULL frame\n");
				sendEof (player);
				break;
			} else if (ret != 0) {
				/* no more output */
				break;
			}

			if (!formatKnown) {
				setFormat (player, frame);
				formatKnown = true;
			}

			/* XXX: suppresses warning from resample filter */
			if (frame->pts == (int64_t) AV_NOPTS_VALUE) {
				frame->pts = 0;
			}
			const int64_t pts = frame->pts;
			pthread_mutex_lock (&player->aoplayLock);
			ret = av_buffersrc_write_frame (player->fabuf, frame);
			assert (ret >= 0);

			while (true) {
				const int64_t bufferHealth = timeBase *
						(double) (pts - player->lastTimestamp);
				if (bufferHealth <= minBufferHealth || shouldQuit (player) ||
						shouldSeek (player)) {
					break;
				}
				debugPrint (DEBUG_AUDIO, "decoding buffer filled health %"PRIi64" minHealth %"PRIi64"\n",
						bufferHealth, minBufferHealth);
				/* Buffer get healthy, resume */
				player->prebuffer = false;
				pthread_cond_broadcast (&player->aoplayCond);
				/* Buffer is healthy enough, wait */
				pthread_cond_wait (&player->aoplayCond, &player->aoplayLock);
				debugPrint (DEBUG_AUDIO, "ao play signalled it needs more data health %"PRIi64" minHealth %"PRIi64"\n",
						bufferHealth, minBufferHealth);
			}
			pthread_mutex_unlock (&player->aoplayLock);
		}

		av_packet_unref (pkt);
	}
	av_frame_free (&frame);
	av_packet_free (&pkt);
	debugPrint (DEBUG_AUDIO, "decoder is done, waiting for ao player\n");
	pthread_join (aoplaythread, NULL);

	return ret;
}

static void finish (player_t * const player) {
	ao_close (player->aoDev);
	player->aoDev = NULL;
	pthread_mutex_lock (&player->aoplayLock);
	if (player->fgraph != NULL) {
		avfilter_graph_free (&player->fgraph);
		player->fgraph = NULL;
	}
	pthread_mutex_unlock (&player->aoplayLock);
	if (player->cctx != NULL) {
		avcodec_free_context (&player->cctx);
		player->cctx = NULL;
	}
	if (player->fctx != NULL) {
		avformat_close_input (&player->fctx);
	}
	pthread_mutex_lock (&player->lock);
	BarBuffer_t * const buffer = player->buffer;
	player->buffer = NULL;
	pthread_mutex_unlock (&player->lock);
	BarBufferDestroy (buffer);
}

/*	player thread; for every song a new thread is started
 *	@param audioPlayer structure
 *	@return PLAYER_RET_*
 */
void *BarPlayerThread (void *data) {
	assert (data != NULL);

	player_t * const player = data;
	uintptr_t pret = PLAYER_RET_OK;

	bool retry;
	do {
		retry = false;
		if (openStream (player)) {
			if (openFilter (player) && openDevice (player)) {
				changeMode (player, PLAYER_PLAYING);
				BarPlayerSetVolume (player);
				const int ret = play (player);
				retry = (ret == AVERROR_INVALIDDATA ||
						 ret == -ECONNRESET) &&
						!player->interrupted &&
						/* the download has been retried already */
						BarBufferGetError (player->buffer) == 0;
			} else {
				/* filter missing or audio device busy */
				pret = PLAYER_RET_HARDFAIL;
			}
		} else {
			/* stream not found, unless the user skipped this song */
			pret = shouldQuit (player) ? PLAYER_RET_OK :
					PLAYER_RET_SOFTFAIL;
		}
		changeMode (player, PLAYER_WAITING);
		finish (player);
	} while (retry);

	changeMode (player, PLAYER_FINISHED);

	return (void *) pret;
}

void *BarAoPlayThread (void *data) {
	assert (data != NULL);

	player_t * const player = data;

	AVFrame *filteredFrame = NULL;
	filteredFrame = av_frame_alloc ();
	assert (filteredFrame != NULL);

	int ret;
	const double timeBase = av_q2d (av_buffersink_get_time_base (player->fbufsink)),
			timeBaseSt = av_q2d (player->st->time_base);
	while (!shouldQuit(player)) {
		pthread_mutex_lock (&player->aoplayLock);
		if (player->prebuffer && !shouldQuit (player)) {
			pthread_cond_wait (&player->aoplayCond, &player->aoplayLock);
			pthread_mutex_unlock (&player->aoplayLock);
			continue;
		}
		/* there is no filter graph if seeking failed */
		ret = player->fgraph == NULL ? AVERROR_EOF :
				av_buffersink_get_frame (player->fbufsink, filteredFrame);
		if (ret == AVERROR_EOF || shouldQuit (player)) {
			/* we are done here; must not be delayed, or the decoder could still
			 * accept a seek request */
			player->aoDone = true;
			pthread_cond_broadcast (&player->aoplayCond);
			pthread_mutex_unlock (&player->aoplayLock);
			debugPrint (DEBUG_AUDIO, "ao player got EOF, exiting\n");
			break;
		} else if (ret < 0) {
			/* wait for more frames */
			debugPrint (DEBUG_AUDIO, "ao player is waiting for more frames after code %i (%s)\n",
					ret, av_err2str (ret));
			player->starving = true;
			pthread_cond_broadcast (&player->aoplayCond);
			pthread_cond_wait (&player->aoplayCond, &player->aoplayLock);
			pthread_mutex_unlock (&player->aoplayLock);
			continue;
		}
		player->starving = false;
		const unsigned int generation = player->generation;
		pthread_mutex_unlock (&player->aoplayLock);

		const int numChannels = filteredFrame->ch_layout.nb_channels;
		const int bps = av_get_bytes_per_sample (filteredFrame->format);
		ao_play (player->aoDev, (char *) filteredFrame->data[0],
				filteredFrame->nb_samples * numChannels * bps);

		const double timestamp = (double) filteredFrame->pts * timeBase;
		const unsigned int songPlayed = timestamp;

		pthread_mutex_lock (&player->lock);
		if (player->generation == generation) {
			player->songPlayed = songPlayed;
		}
		/* pausing */
		if (player->doPause) {
			do {
				debugPrint (DEBUG_AUDIO, "ao player is paused\n");
				pthread_cond_wait (&player->cond, &player->lock);
			} while (player->doPause);
			debugPrint (DEBUG_AUDIO, "ao player continues\n");
		}
		pthread_mutex_unlock (&player->lock);

		/* lastTimestamp must be the last pts, but expressed in terms of
		 * st->time_base, not the sink’s time_base. */
		const int64_t lastTimestamp = timestamp/timeBaseSt;
		/* notify download thread, we might need more data */
		pthread_mutex_lock (&player->aoplayLock);
		/* do not overwrite position if there was a jump in the meantime */
		if (player->generation == generation) {
			player->lastTimestamp = lastTimestamp;
		}
		pthread_cond_broadcast (&player->aoplayCond);
		pthread_mutex_unlock (&player->aoplayLock);

		av_frame_unref (filteredFrame);
	}
	av_frame_free (&filteredFrame);
	pthread_mutex_lock (&player->aoplayLock);
	player->aoDone = true;
	pthread_cond_broadcast (&player->aoplayCond);
	pthread_mutex_unlock (&player->aoplayLock);
	debugPrint (DEBUG_AUDIO, "ao player is done\n");

	return (void *) 0;
}
