/*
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

/* download an entire song into memory while it is being played
 *
 * A thread fetches the file as fast as possible and appends it to a buffer.
 * The demuxer reads from that buffer through an AVIOContext and waits if it
 * is faster than the download. Nothing is discarded until the buffer is
 * destroyed, so the reader is free to move to any position.
 */

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>

#include "buffer.h"
#include "debug.h"

#define CHUNK_SIZE (32*1024)
#define INITIAL_CAPACITY (4*1024*1024)
/* refuse to fill the memory with something that is not a song */
#define MAX_CAPACITY ((size_t) 512*1024*1024)

/*	wait for changes, but not longer than ms milliseconds; lock must be held
 */
static void waitFor (BarBuffer_t * const b, const unsigned int ms) {
	struct timespec ts;
	clock_gettime (CLOCK_REALTIME, &ts);
	ts.tv_sec += ms/1000;
	ts.tv_nsec += (long) (ms%1000) * 1000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec += 1;
		ts.tv_nsec -= 1000000000;
	}
	pthread_cond_timedwait (&b->cond, &b->lock, &ts);
}

/*	ffmpeg callback for blocking network functions, returns 1 to abort
 */
static int downloadIntCb (void * const data) {
	BarBuffer_t * const b = data;
	pthread_mutex_lock (&b->lock);
	const bool ret = b->abort;
	pthread_mutex_unlock (&b->lock);
	return ret;
}

/*	open url at offset
 */
static int openUrl (BarBuffer_t * const b, AVIOContext ** const in,
		const size_t offset) {
	const AVIOInterruptCB intCb = {.callback = downloadIntCb, .opaque = b};
	AVDictionary *options = NULL;
	/* in microseconds */
	av_dict_set_int (&options, "timeout", (int64_t) b->timeout*1000000, 0);
	if (offset > 0) {
		av_dict_set_int (&options, "offset", offset, 0);
	}
	const int ret = avio_open2 (in, b->url, AVIO_FLAG_READ, &intCb, &options);
	av_dict_free (&options);
	return ret;
}

/*	make room for len more bytes; lock must be held
 */
static bool reserve (BarBuffer_t * const b, const size_t len) {
	const size_t need = b->size + len;
	if (need <= b->capacity) {
		return true;
	}
	if (need > MAX_CAPACITY) {
		return false;
	}
	size_t capacity = b->capacity > 0 ? b->capacity*2 : INITIAL_CAPACITY;
	if (b->total > 0 && b->total >= need && b->total <= MAX_CAPACITY) {
		capacity = b->total;
	}
	if (capacity < need) {
		capacity = need;
	}
	uint8_t * const data = realloc (b->data, capacity);
	if (data == NULL) {
		return false;
	}
	b->data = data;
	b->capacity = capacity;
	return true;
}

/*	read from in until the end of file or an error occurs; the first skip bytes
 *	are ignored. returns AVERROR_EOF if the file is complete.
 */
static int fetch (BarBuffer_t * const b, AVIOContext * const in, size_t skip) {
	unsigned char chunk[CHUNK_SIZE];
	while (true) {
		int ret = avio_read_partial (in, chunk, sizeof (chunk));

		pthread_mutex_lock (&b->lock);
		if (b->abort) {
			ret = AVERROR_EXIT;
		} else if (ret == 0 || ret == AVERROR_EOF ||
				(ret == AVERROR (EIO) && b->total == 0)) {
			/* ffmpeg returns EIO if the file's size is unknown and the server
			 * closes the connection, which is the only way to end it */
			/* connection closed early? */
			ret = b->total > 0 && b->size < b->total ?
					AVERROR (ECONNRESET) : AVERROR_EOF;
		} else if (ret > 0) {
			const size_t len = ret;
			const size_t ignore = len < skip ? len : skip;
			skip -= ignore;
			if (reserve (b, len - ignore)) {
				memcpy (b->data + b->size, chunk + ignore, len - ignore);
				b->size += len - ignore;
				pthread_cond_broadcast (&b->cond);
			} else {
				ret = AVERROR (ENOMEM);
			}
		}
		pthread_mutex_unlock (&b->lock);

		if (ret < 0) {
			return ret;
		}
	}
}

static void *downloadThread (void *data) {
	BarBuffer_t * const b = data;
	unsigned int retries = 0;
	int ret;

	while (true) {
		/* size is modified by this thread only */
		const size_t before = b->size;
		size_t skip = 0;
		AVIOContext *in = NULL;

		ret = openUrl (b, &in, before);
		if (ret < 0 && ret != AVERROR_EXIT && before > 0) {
			/* the server might not support ranges, start over */
			skip = before;
			ret = openUrl (b, &in, 0);
		}
		if (ret >= 0) {
			const int64_t total = avio_size (in);
			pthread_mutex_lock (&b->lock);
			if (!b->opened) {
				b->total = total > 0 ? total : 0;
				b->opened = true;
				pthread_cond_broadcast (&b->cond);
			}
			pthread_mutex_unlock (&b->lock);

			ret = fetch (b, in, skip);
			avio_closep (&in);
		}
		debugPrint (DEBUG_AUDIO, "download stopped at %zu of %zu bytes with "
				"code %i (%s)\n", b->size, b->total, ret, av_err2str (ret));

		/* nothing received at all, let the player handle this */
		if (ret == AVERROR_EOF || ret == AVERROR_EXIT ||
				ret == AVERROR (ENOMEM) || b->size == 0) {
			break;
		}
		if (b->size > before) {
			retries = 0;
		}
		if (retries >= b->maxRetry) {
			break;
		}
		++retries;

		pthread_mutex_lock (&b->lock);
		if (!b->abort) {
			waitFor (b, 500);
		}
		pthread_mutex_unlock (&b->lock);
	}

	pthread_mutex_lock (&b->lock);
	if (ret == AVERROR_EOF) {
		b->total = b->size;
		b->error = 0;
	} else {
		b->error = ret;
	}
	b->opened = true;
	b->finished = true;
	pthread_cond_broadcast (&b->cond);
	pthread_mutex_unlock (&b->lock);

	return NULL;
}

/*	wait for new data; lock must be held. returns false if the reader should
 *	give up
 */
static bool readerWait (BarBuffer_t * const b) {
	/* must not be called with the lock held, since it may lock others */
	pthread_mutex_unlock (&b->lock);
	const bool abort = b->shouldAbort (b->shouldAbortData);
	pthread_mutex_lock (&b->lock);
	if (abort) {
		return false;
	}
	if (!b->finished) {
		waitFor (b, 100);
	}
	return true;
}

/*	AVIOContext callback, read up to len bytes
 */
static int readCb (void *data, uint8_t *dest, int len) {
	BarBuffer_t * const b = data;
	int ret;

	if (b->shouldAbort (b->shouldAbortData)) {
		return AVERROR_EXIT;
	}

	pthread_mutex_lock (&b->lock);
	while (true) {
		if (b->pos < b->size) {
			const size_t avail = b->size - b->pos;
			ret = avail < (size_t) len ? (int) avail : len;
			memcpy (dest, b->data + b->pos, ret);
			b->pos += ret;
			break;
		} else if (b->finished) {
			ret = b->error != 0 ? b->error : AVERROR_EOF;
			break;
		} else if (b->total > 0 && b->pos >= b->total) {
			ret = AVERROR_EOF;
			break;
		} else if (!readerWait (b)) {
			ret = AVERROR_EXIT;
			break;
		}
	}
	pthread_mutex_unlock (&b->lock);
	return ret;
}

/*	AVIOContext callback, change read position. The position may not be
 *	available yet, readCb waits for it.
 */
static int64_t seekCb (void *data, int64_t offset, int whence) {
	BarBuffer_t * const b = data;
	int64_t ret;

	pthread_mutex_lock (&b->lock);
	whence &= ~AVSEEK_FORCE;
	if (whence == AVSEEK_SIZE || whence == SEEK_END) {
		while (!b->opened) {
			if (!readerWait (b)) {
				pthread_mutex_unlock (&b->lock);
				return AVERROR_EXIT;
			}
		}
	}
	if (whence == AVSEEK_SIZE) {
		ret = b->total > 0 ? (int64_t) b->total : AVERROR (ENOSYS);
	} else {
		if (whence == SEEK_CUR) {
			offset += b->pos;
		} else if (whence == SEEK_END) {
			offset = b->total > 0 ? offset + (int64_t) b->total : -1;
		}
		if (offset < 0) {
			ret = AVERROR (EINVAL);
		} else {
			b->pos = offset;
			ret = offset;
		}
	}
	pthread_mutex_unlock (&b->lock);
	return ret;
}

/*	start downloading url, which must be valid until the buffer is destroyed
 *	@param network timeout in seconds
 *	@param give up after this many retries without receiving any data
 *	@param called regularly while reading, return true to abort
 *	@return buffer or NULL
 */
BarBuffer_t *BarBufferCreate (const char * const url,
		const unsigned int timeout, const unsigned int maxRetry,
		bool (*shouldAbort) (void *), void * const shouldAbortData) {
	assert (url != NULL);
	assert (shouldAbort != NULL);

	BarBuffer_t * const b = calloc (1, sizeof (*b));
	if (b == NULL) {
		return NULL;
	}
	b->url = url;
	b->timeout = timeout;
	b->maxRetry = maxRetry;
	b->shouldAbort = shouldAbort;
	b->shouldAbortData = shouldAbortData;

	unsigned char * const ioBuf = av_malloc (CHUNK_SIZE);
	if (ioBuf == NULL) {
		free (b);
		return NULL;
	}
	b->avio = avio_alloc_context (ioBuf, CHUNK_SIZE, 0, b, readCb, NULL,
			seekCb);
	if (b->avio == NULL) {
		av_free (ioBuf);
		free (b);
		return NULL;
	}

	pthread_mutex_init (&b->lock, NULL);
	pthread_cond_init (&b->cond, NULL);
	if (pthread_create (&b->thread, NULL, downloadThread, b) != 0) {
		pthread_cond_destroy (&b->cond);
		pthread_mutex_destroy (&b->lock);
		av_freep (&b->avio->buffer);
		avio_context_free (&b->avio);
		free (b);
		return NULL;
	}
	return b;
}

/*	stop download and free all memory; the demuxer must be closed already
 */
void BarBufferDestroy (BarBuffer_t * const b) {
	if (b == NULL) {
		return;
	}

	pthread_mutex_lock (&b->lock);
	b->abort = true;
	pthread_cond_broadcast (&b->cond);
	pthread_mutex_unlock (&b->lock);
	pthread_join (b->thread, NULL);

	pthread_cond_destroy (&b->cond);
	pthread_mutex_destroy (&b->lock);
	/* may have been replaced by ffmpeg */
	av_freep (&b->avio->buffer);
	avio_context_free (&b->avio);
	free (b->data);
	free (b);
}

/*	0 or av error code if the download failed
 */
int BarBufferGetError (BarBuffer_t * const b) {
	pthread_mutex_lock (&b->lock);
	const int ret = b->error;
	pthread_mutex_unlock (&b->lock);
	return ret;
}

/*	fraction of the file downloaded so far, 0 if its size is unknown
 */
double BarBufferGetProgress (BarBuffer_t * const b) {
	pthread_mutex_lock (&b->lock);
	const double ret = b->total > 0 ? (double) b->size / (double) b->total : 0;
	pthread_mutex_unlock (&b->lock);
	return ret;
}
