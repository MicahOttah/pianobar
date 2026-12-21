/* Play a single url into a named pipe, using the real player code.
 *
 * usage: player_test <url> <pipe> [quit|interrupt <milliseconds>]
 */

#include "../src/config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../src/debug.h"
#include "../src/main.h"
#include "../src/player.h"

/* usually defined by main.c */
sig_atomic_t *interrupted = NULL;

static double now (void) {
	struct timespec ts;
	clock_gettime (CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec/1e9;
}

int main (int argc, char **argv) {
	static BarSettings_t settings;
	static player_t player;

	if (argc != 3 && argc != 5) {
		return 2;
	}

	debugEnable ();
	BarPlayerInit (&player, &settings);
	BarSettingsInit (&settings);
	BarSettingsRead (&settings);
	settings.audioPipe = argv[2];
	settings.timeout = 2;
	settings.maxRetry = 3;
	player.url = argv[1];
	player.mode = PLAYER_WAITING;

	pthread_t thread;
	pthread_create (&thread, NULL, BarPlayerThread, &player);

	double start = now ();
	if (argc == 5) {
		const int ms = atoi (argv[4]);
		const struct timespec delay = {ms/1000, (ms%1000)*1000000L};
		nanosleep (&delay, NULL);
		start = now ();
		if (strcmp (argv[3], "quit") == 0) {
			/* same as BarUiDoSkipSong */
			pthread_mutex_lock (&player.lock);
			player.doQuit = true;
			pthread_cond_broadcast (&player.cond);
			pthread_mutex_unlock (&player.lock);
			pthread_mutex_lock (&player.aoplayLock);
			pthread_cond_broadcast (&player.aoplayCond);
			pthread_mutex_unlock (&player.aoplayLock);
		} else {
			player.interrupted = 1;
		}
	}

	void *ret;
	pthread_join (thread, &ret);
	printf ("\nresult=%d seconds=%.2f played=%u duration=%u\n",
			(int) (intptr_t) ret, now () - start, player.songPlayed,
			player.songDuration);
	return 0;
}
