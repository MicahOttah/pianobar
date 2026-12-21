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

/* whole-song download buffer, see buffer.c */

#pragma once

#include "config.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libavformat/avio.h>

typedef struct {
	pthread_mutex_t lock;
	/* broadcast whenever any of the attributes below changes */
	pthread_cond_t cond;

	/* protected by mutex */
	uint8_t *data;
	/* bytes available/allocated */
	size_t size, capacity;
	/* size of the entire file, 0 if unknown */
	size_t total;
	/* server responded, total is valid */
	bool opened;
	/* download thread is done, see error */
	bool finished;
	/* ask download thread to stop */
	bool abort;
	/* 0 or av error code */
	int error;

	/* not protected, read-only while the thread is running */
	const char *url;
	unsigned int timeout, maxRetry;
	pthread_t thread;

	/* only used by the reader */
	size_t pos;
	AVIOContext *avio;
	/* returns true if a blocking read should be aborted */
	bool (*shouldAbort) (void *);
	void *shouldAbortData;
} BarBuffer_t;

BarBuffer_t *BarBufferCreate (const char * const url,
		const unsigned int timeout, const unsigned int maxRetry,
		bool (*shouldAbort) (void *), void * const shouldAbortData);
void BarBufferDestroy (BarBuffer_t * const b);
int BarBufferGetError (BarBuffer_t * const b);
double BarBufferGetProgress (BarBuffer_t * const b);
