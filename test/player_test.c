/* Play a single url into a named pipe, using the real player code.
 *
 * usage: player_test <url> <pipe> [quit|interrupt <milliseconds>]
 *        player_test <url> <pipe> stdin
 */

#include "../src/config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../src/debug.h"
#include "../src/main.h"
#include "../src/player.h"
#include "../src/ui_dispatch.h"

/* usually defined by main.c */
sig_atomic_t *interrupted = NULL;

static BarApp_t app;

static double now (void) {
	struct timespec ts;
	clock_gettime (CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec/1e9;
}

/*	same as BarUiDoSkipSong
 */
static void quit (player_t * const player) {
	pthread_mutex_lock (&player->lock);
	player->doQuit = true;
	player->doPause = false;
	pthread_cond_broadcast (&player->cond);
	pthread_mutex_unlock (&player->lock);
	pthread_mutex_lock (&player->aoplayLock);
	pthread_cond_broadcast (&player->aoplayCond);
	pthread_mutex_unlock (&player->aoplayLock);
}

/*	send input to the user interface, like BarMainHandleUserInput
 */
static void sendKeys (const char * const keys) {
	PianoSong_t song;
	int fds[2];

	memset (&song, 0, sizeof (song));
	if (pipe (fds) != 0 ||
			write (fds[1], keys+1, strlen (keys+1)) < 0) {
		abort ();
	}
	app.input.fds[0] = fds[0];
	app.input.fds[1] = -1;
	FD_ZERO (&app.input.set);
	FD_SET (fds[0], &app.input.set);
	app.input.maxfd = fds[0]+1;
	BarUiDispatch (&app, keys[0], NULL, &song, true, BAR_DC_GLOBAL);
	close (fds[0]);
	close (fds[1]);
}

int main (int argc, char **argv) {

	if (argc < 3 || argc > 5) {
		return 2;
	}

	debugEnable ();
	BarPlayerInit (&app.player, &app.settings);
	BarSettingsInit (&app.settings);
	BarSettingsRead (&app.settings);
	app.settings.audioPipe = argv[2];
	app.settings.timeout = 2;
	app.settings.maxRetry = 3;
	app.player.url = argv[1];
	app.player.mode = PLAYER_WAITING;

	pthread_t thread;
	pthread_create (&thread, NULL, BarPlayerThread, &app.player);

	double start = now ();
	if (argc == 5) {
		const int ms = atoi (argv[4]);
		const struct timespec delay = {ms/1000, (ms%1000)*1000000L};
		nanosleep (&delay, NULL);
		start = now ();
		if (strcmp (argv[3], "quit") == 0) {
			quit (&app.player);
		} else {
			app.player.interrupted = 1;
		}
	} else if (argc == 4) {
		char line[64];
		int value;
		while (fgets (line, sizeof (line), stdin) != NULL) {
			if (sscanf (line, "seek %i", &value) == 1) {
				printf ("seek=%i\n", BarPlayerSeek (&app.player, value, false));
			} else if (sscanf (line, "skip %i", &value) == 1) {
				printf ("skip=%i\n", BarPlayerSeek (&app.player, value, true));
			} else if (sscanf (line, "pause %i", &value) == 1) {
				pthread_mutex_lock (&app.player.lock);
				app.player.doPause = value;
				pthread_cond_broadcast (&app.player.cond);
				pthread_mutex_unlock (&app.player.lock);
				printf ("paused=%i\n", value);
			} else if (sscanf (line, "volume %i", &value) == 1) {
				app.settings.volume = value;
				BarPlayerSetVolume (&app.player);
				printf ("volume=%i\n", value);
			} else if (strncmp (line, "keys ", 5) == 0) {
				sendKeys (line+5);
				printf ("\nkeys=1\n");
			} else if (strcmp (line, "time\n") == 0) {
				unsigned int played, duration, buffered;
				BarPlayerGetTime (&app.player, &played, &duration, &buffered);
				printf ("time=%u/%u/%u\n", played, duration, buffered);
			} else {
				start = now ();
				quit (&app.player);
			}
			fflush (stdout);
		}
	}

	void *ret;
	pthread_join (thread, &ret);
	char format[64];
	BarPlayerGetFormat (&app.player, format, sizeof (format));
	printf ("\nformat=%s\n", format);
	printf ("\nresult=%d seconds=%.2f played=%u duration=%u\n",
			(int) (intptr_t) ret, now () - start, app.player.songPlayed,
			app.player.songDuration);
	return 0;
}
