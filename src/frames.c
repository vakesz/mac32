// Frame times, for MAC32_FRAMESTATS=1 and MAC32_FRAMECSV=<file>: measured where
// every game shows its frame, -[NSOpenGLContext flushBuffer] (see objc.m).
#include "mac32.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int compare(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

uint32_t frames_shown;
void frame_shown(void)
{
	frames_shown++;
	static int on = -1;
	static double last, started, frames[8192];
	static unsigned count, written;
	static FILE *csv;
	if (on < 0) {
		on = getenv("MAC32_FRAMESTATS") != NULL;
		const char *path = getenv("MAC32_FRAMECSV");
		if (on && path) csv = fopen(path, "w");
	}
	if (guestprof_on) guestprof_frame();
	if (!on) return;
	double t = now();
	if (csv && last) {
		fprintf(csv, "%.9f,%.9f\n", t, (t - last) * 1000);
		if (!(++written % 120)) fflush(csv);
	}
	if (last && count < sizeof frames / sizeof *frames) frames[count++] = (t - last) * 1000;
	last = t;
	if (!started) started = t;
	if (t - started < 5 || !count) return;
	qsort(frames, count, sizeof *frames, compare);
	fprintf(stderr, "[frames] %.1f FPS; median %.2f ms; p99 %.2f ms; max %.2f ms (%u frames)\n",
	        count / (t - started), frames[count / 2], frames[(count - 1) * 99 / 100], frames[count - 1], count);
	count = 0;
	started = t;
}
