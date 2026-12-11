/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * x11.c - integration test for the X11 side of the bridge.
 *
 * Needs an X server (Xvfb in CI); the window is mapped so the server can
 * really copy the MIT-SHM segments and report completions.  It checks the
 * presented pixels, the quality cap and the damage-only upload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <X11/Xutil.h>

#include "x11_handler.h"

static int failures;

#define CHECK(condition, ...) do { \
	if(!(condition)) { \
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
		failures++; \
	} \
} while(0)

static void fill(unsigned char *frame, unsigned int width, unsigned int height,
		 unsigned char red, unsigned char green, unsigned char blue) {
	unsigned int i;

	for(i = 0; i < width * height; i++) {
		frame[i * 4 + 0] = blue;
		frame[i * 4 + 1] = green;
		frame[i * 4 + 2] = red;
		frame[i * 4 + 3] = 0xff;
	}
}

static int pixel_is(struct xdata *data, int x, int y,
		    unsigned char red, unsigned char green, unsigned char blue) {
	XImage *image;
	unsigned long pixel;
	int ok;

	XSync(data->display, False);
	image = XGetImage(data->display, data->window, x, y, 1, 1, AllPlanes, ZPixmap);
	if(!image) {
		fprintf(stderr, "FAIL: XGetImage failed\n");
		failures++;
		return 0;
	}
	pixel = XGetPixel(image, 0, 0);
	ok = pixel == (((unsigned long) red << 16) |
		       ((unsigned long) green << 8) | blue);
	XDestroyImage(image);
	return ok;
}

static void present_full(struct xdata *data, const unsigned char *frame,
			 unsigned int width, unsigned int height) {
	xhandler_upload(data, frame, width * height * 4, (int32_t) (width * 4),
			0, 0, width, height, 0);
	xhandler_present(data, 0, 0, data->width, data->height);
	xhandler_routine(data);
	XSync(data->display, False);
	xhandler_routine(data);
}

int main(void) {
	struct options opts;
	struct xdata *data;
	unsigned char frame[32 * 16 * 4];
	int i;

	memset(&opts, 0, sizeof(opts));
	opts.title = "wayland-share-bridge x11 test";
	opts.class_name = "wayland-share-bridge-test";

	data = xhandler_init(&opts);
	if(!data) {
		const char *display = getenv("DISPLAY");

		/* Under xvfb-run DISPLAY is set: a failure there is a real one. */
		if(display && *display) {
			fprintf(stderr, "FAIL: DISPLAY=%s but xhandler_init failed\n", display);
			return 1;
		}
		printf("no DISPLAY; skipping the X11 test\n");
		return 0;
	}

	xhandler_resize(data, 32, 16, 0);
	xhandler_set_mapped(data, 1);

	/* An expose means the window contents are gone; the next frame has to
	 * be a full repaint. */
	XClearArea(data->display, data->window, 0, 0, 0, 0, True);
	XSync(data->display, False);
	xhandler_routine(data);
	CHECK(xhandler_repaint_pending(data), "expose schedules a full repaint");

	/* A few full frames: with SHM this exercises the double buffer and the
	 * completion event. */
	fill(frame, 32, 16, 0x11, 0x22, 0x33);
	for(i = 0; i < 4; i++) {
		present_full(data, frame, 32, 16);
		usleep(2000);
	}
	CHECK(pixel_is(data, 1, 1, 0x11, 0x22, 0x33), "first full frame presented");
	if(data->use_shm)
		printf("SHM completions: %d, waits: %d\n",
		       data->shm_completions, data->shm_waits);

	/* The quality cap reallocates the mirror; the next frame must be full. */
	xhandler_set_max_size(data, 16, 8);
	fill(frame, 32, 16, 0x44, 0x55, 0x66);
	present_full(data, frame, 32, 16);
	CHECK(data->width == 16 && data->height == 8, "capped mirror is 16x8 (got %ux%u)",
	      data->width, data->height);
	CHECK(data->scaled, "capped mirror is scaled");
	CHECK(pixel_is(data, 1, 1, 0x44, 0x55, 0x66), "capped frame presented");

	/* Only the left half changed: the damage upload must touch just that
	 * part of the scaled image. */
	fill(frame, 32, 16, 0x77, 0x88, 0x99);
	{
		struct frame_rect damage = { 0, 0, 16, 16 };
		struct frame_rect present;

		CHECK(xhandler_upload_damage(data, frame, sizeof(frame), 32 * 4,
					     0, 0, 32, 16, 0,
					     &damage, &present) == 0,
		      "damage upload succeeded");
		CHECK(present.width > 0 && present.height > 0, "damage has a present rect");
		xhandler_present(data, present.x, present.y, present.width, present.height);
		xhandler_routine(data);
		XSync(data->display, False);
		xhandler_routine(data);
	}
	CHECK(pixel_is(data, 2, 2, 0x77, 0x88, 0x99), "damaged pixel updated");
	CHECK(pixel_is(data, 12, 2, 0x44, 0x55, 0x66), "undamaged pixel kept");

	/* Rotated damage cannot use the rectangle mapping; the caller falls
	 * back to a full upload. */
	{
		struct frame_rect damage = { 0, 0, 4, 4 };
		struct frame_rect present;

		CHECK(xhandler_upload_damage(data, frame, sizeof(frame), 32 * 4,
					     0, 0, 32, 16, 1,
					     &damage, &present) != 0,
		      "rotated damage is rejected");
	}

	xhandler_set_mapped(data, 0);
	xhandler_destroy(data);

	if(failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("all X11 tests passed\n");
	return 0;
}
