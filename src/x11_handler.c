/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * x11_handler.c - the X11 side of the bridge.
 *
 * Creates a plain X11 window that X11 clients (WPS Office, Zoom, Feishu,
 * Electron apps, ...) can see and capture, then paints every received frame
 * into it.  When the server supports MIT-SHM two segments are used, so the
 * server can copy one frame while the next one is being converted;
 * otherwise plain XPutImage() is used.
 *
 * The PipeWire backend delivers frames from its own thread while the event
 * loop keeps touching the window, so the image state is protected by one
 * mutex.  The lock is also where a frame waits for the server to release the
 * segment it was presented from.
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/shape.h>

#include <sys/ipc.h>
#include <sys/shm.h>

#include "image_convert.h"
#include "x11_handler.h"

/* How long a presentation may wait for the ShmCompletion event. */
#define SHM_WAIT_MS 100

/*
 * The default Xlib error handler exits the process.  A BadLength (an
 * oversized PutImage) or a BadWindow (the window vanished with the
 * compositor) must not take the whole bridge down, so errors are logged and
 * the loop keeps running.
 */
static int x_error_handler(Display *display, XErrorEvent *event) {
	char text[128];

	XGetErrorText(display, event->error_code, text, sizeof(text));
	fprintf(stderr, "X11 error: %s (request %d.%d)\n", text,
		event->request_code, event->minor_code);
	return 0;
}

static void set_cardinal(Display *dpy, Window win, const char *name, unsigned long value) {
	Atom atom = XInternAtom(dpy, name, False);

	XChangeProperty(dpy, win, atom, XA_CARDINAL, 32, PropModeReplace,
		(unsigned char *) &value, 1);
}

static void set_window_type(Display *dpy, Window win) {
	Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
	Atom normal = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_NORMAL", False);

	XChangeProperty(dpy, win, type, XA_ATOM, 32, PropModeReplace,
		(unsigned char *) &normal, 1);
}

/*
 * WM_NAME is Latin-1 per ICCCM; window pickers read _NET_WM_NAME.  Both are
 * set so non-ASCII titles show up correctly.
 */
static void set_window_name(Display *dpy, Window win, const char *title) {
	Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	Atom net_name = XInternAtom(dpy, "_NET_WM_NAME", False);
	Atom net_icon = XInternAtom(dpy, "_NET_WM_ICON_NAME", False);
	size_t length = strlen(title);

	XStoreName(dpy, win, title);
	XChangeProperty(dpy, win, net_name, utf8, 8, PropModeReplace,
		(const unsigned char *) title, (int) length);
	XChangeProperty(dpy, win, net_icon, utf8, 8, PropModeReplace,
		(const unsigned char *) title, (int) length);
}

/*
 * The window is never meant to appear in a task list or pager: it is an
 * off-screen paint target that only exists so X11 clients can capture it.
 */
static void set_window_state(Display *dpy, Window win) {
	Atom state = XInternAtom(dpy, "_NET_WM_STATE", False);
	Atom atoms[2];

	atoms[0] = XInternAtom(dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
	atoms[1] = XInternAtom(dpy, "_NET_WM_STATE_SKIP_PAGER", False);

	XChangeProperty(dpy, win, state, XA_ATOM, 32, PropModeReplace,
		(unsigned char *) atoms, 2);
}

/*
 * Hidden: an empty input region, so clicks go through to whatever is below.
 * Shown: a full input region, because a compositor cannot target a window
 * that is not under the pointer - Hyprland's Super+drag hits whatever surface
 * accepts input at the cursor, so a click-through window cannot be dragged.
 */
static void set_input_region(Display *dpy, Window win, int interactive,
			     unsigned int width, unsigned int height) {
	XserverRegion region;

	if(interactive) {
		XRectangle rect;

		/*
		 * Use the size the caller knows about, not XGetWindowAttributes():
		 * a resize issues XConfigureWindow and the server has not applied
		 * it yet, so the attributes still report the previous size and the
		 * input region would stay too small to grab the window.
		 */
		if(width == 0 || height == 0) {
			XWindowAttributes attr;

			if(!XGetWindowAttributes(dpy, win, &attr))
				return;
			width = (unsigned int) attr.width;
			height = (unsigned int) attr.height;
		}
		rect.x = 0;
		rect.y = 0;
		rect.width = (unsigned short) width;
		rect.height = (unsigned short) height;
		region = XFixesCreateRegion(dpy, &rect, 1);
	} else {
		region = XFixesCreateRegion(dpy, NULL, 0);
	}

	XFixesSetWindowShapeRegion(dpy, win, ShapeInput, 0, 0, region);
	XFixesDestroyRegion(dpy, region);
}

/* ------------------------------------------------------------------ */
/* frame buffers                                                      */

/*
 * Drops one slot: the image, the shared segment and the mapping.  A malloc'd
 * buffer belongs to the XImage and is freed by XDestroyImage().
 */
static void slot_release(struct xdata *data, struct xshm_slot *slot) {
	int owned = 0;

	if(slot->image) {
		if(slot->addr) {
			slot->image->data = NULL;	/* pixels belong to the segment */
		} else {
			owned = 1;	/* XDestroyImage() frees the malloc'd buffer */
		}
		XDestroyImage(slot->image);
		slot->image = NULL;
	}
	if(!owned && !slot->addr && slot->buffer)
		free(slot->buffer);	/* XCreateImage() never took ownership */
	if(slot->attached) {
		XSync(data->display, False);
		XShmDetach(data->display, &slot->info);
		slot->attached = 0;
	}
	if(slot->addr) {
		shmdt(slot->addr);
		slot->addr = NULL;
	}
	if(slot->info.shmid >= 0) {
		shmctl(slot->info.shmid, IPC_RMID, NULL);
		slot->info.shmid = -1;
	}
	slot->buffer = NULL;
	slot->busy = 0;
}

static void image_free(struct xdata *data) {
	slot_release(data, &data->slots[0]);
	slot_release(data, &data->slots[1]);
	data->image = NULL;
	data->buffer = NULL;
	data->back = 0;
	data->full_frame = 0;
}

/* Makes the other slot the conversion target of the next frame. */
static void advance_back(struct xdata *data) {
	data->back ^= 1;
	data->image = data->slots[data->back].image;
	data->buffer = data->slots[data->back].buffer;
}

/*
 * The server copies from the segment asynchronously; the ShmCompletion event
 * says when it is done.  XWayland never sends that event and copies
 * synchronously, so after the first wait without a completion the segments are
 * freed with XSync() instead of paying the timeout for every other frame.
 */
static void free_slots_locked(struct xdata *data) {
	XSync(data->display, False);
	data->slots[0].busy = 0;
	data->slots[1].busy = 0;
	pthread_cond_broadcast(&data->presented);
}

static void wait_slot_locked(struct xdata *data, struct xshm_slot *slot) {
	struct timespec deadline;

	if(!slot->busy)
		return;

	data->shm_waits++;
	if(data->shm_completions == 0) {
		free_slots_locked(data);
		return;
	}
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_nsec += SHM_WAIT_MS * 1000000L;
	if(deadline.tv_nsec >= 1000000000L) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000L;
	}
	while(slot->busy) {
		if(pthread_cond_timedwait(&data->presented, &data->lock, &deadline) != 0)
			break;
	}
	if(slot->busy)
		free_slots_locked(data);
}

/* XShmAttach() reports server side failures asynchronously. */
static _Thread_local int shm_attach_failed;

static int shm_error_handler(Display *display, XErrorEvent *event) {
	(void) display;
	(void) event;
	shm_attach_failed = 1;
	return 0;
}

static int shm_slot_alloc(struct xdata *data, struct xshm_slot *slot,
			  unsigned int width, unsigned int height, size_t bytes) {
	Visual *visual = DefaultVisual(data->display, DefaultScreen(data->display));
	int depth = DefaultDepth(data->display, DefaultScreen(data->display));
	int (*old_handler)(Display *, XErrorEvent *);

	slot->info.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
	if(slot->info.shmid < 0)
		return -1;

	slot->info.shmaddr = shmat(slot->info.shmid, NULL, 0);
	if(slot->info.shmaddr == (char *) -1) {
		slot->info.shmaddr = NULL;
		return -1;
	}
	slot->info.readOnly = False;

	shm_attach_failed = 0;
	old_handler = XSetErrorHandler(shm_error_handler);
	XShmAttach(data->display, &slot->info);
	XSync(data->display, False);
	XSetErrorHandler(old_handler);
	if(shm_attach_failed)
		return -1;

	slot->attached = 1;
	slot->addr = slot->info.shmaddr;
	slot->image = XShmCreateImage(data->display, visual, depth, ZPixmap,
				      slot->addr, &slot->info, width, height);
	if(!slot->image || !slot->image->data)
		return -1;

	slot->buffer = (uint32_t *) slot->image->data;
	return 0;
}

static int image_alloc(struct xdata *data, unsigned int width, unsigned int height) {
	size_t bytes = (size_t) width * height * 4;
	Visual *visual = DefaultVisual(data->display, DefaultScreen(data->display));
	int depth = DefaultDepth(data->display, DefaultScreen(data->display));
	int i;

	if(bytes == 0)
		return -1;

	image_free(data);

	if(data->use_shm) {
		int ok = 1;

		for(i = 0; i < 2; i++) {
			if(shm_slot_alloc(data, &data->slots[i], width, height, bytes) != 0) {
				ok = 0;
				break;
			}
		}
		if(ok) {
			data->image = data->slots[0].image;
			data->buffer = data->slots[0].buffer;
			return 0;
		}
		image_free(data);
		/* One failure is enough; do not retry SHM for every resize. */
		data->use_shm = 0;
	}

	for(i = 0; i < 2; i++) {
		struct xshm_slot *slot = &data->slots[i];

		slot->buffer = malloc(bytes);
		if(!slot->buffer)
			goto fail;
		slot->image = XCreateImage(data->display, visual, depth, ZPixmap, 0,
					   (char *) slot->buffer, width, height, 32, 0);
		if(!slot->image)
			goto fail;
	}

	data->image = data->slots[0].image;
	data->buffer = data->slots[0].buffer;
	return 0;

fail:
	image_free(data);
	return -1;
}

struct xdata *xhandler_init(const struct options *opts) {
	struct xdata *data;
	XSetWindowAttributes attrs;
	XClassHint class_hint;

	if(!XInitThreads()) {
		fprintf(stderr, "Cannot initialise Xlib threading support\n");
		return NULL;
	}

	XSetErrorHandler(x_error_handler);

	data = calloc(1, sizeof(struct xdata));
	if(!data)
		return NULL;
	data->slots[0].info.shmid = -1;
	data->slots[1].info.shmid = -1;
	if(pthread_mutex_init(&data->lock, NULL) != 0) {
		free(data);
		return NULL;
	}
	if(pthread_cond_init(&data->presented, NULL) != 0) {
		pthread_mutex_destroy(&data->lock);
		free(data);
		return NULL;
	}

	data->display = XOpenDisplay(NULL);
	if(!data->display) {
		fprintf(stderr, "Cannot open X11 display (is DISPLAY set?)\n");
		pthread_cond_destroy(&data->presented);
		pthread_mutex_destroy(&data->lock);
		free(data);
		return NULL;
	}

	data->use_shm = XShmQueryExtension(data->display) ? 1 : 0;
	if(data->use_shm) {
		int base = XShmGetEventBase(data->display);

		data->shm_event_base = base >= 0 ? base + ShmCompletion : 0;
		if(!data->shm_event_base)
			data->use_shm = 0;
	}

	attrs.background_pixel = 0;
	attrs.event_mask = ExposureMask | StructureNotifyMask;

	data->window = XCreateWindow(data->display, DefaultRootWindow(data->display),
		0, 0, 800, 600, 0, CopyFromParent, InputOutput, CopyFromParent,
		CWBackPixel | CWEventMask, &attrs);
	data->fd = ConnectionNumber(data->display);

	set_window_name(data->display, data->window, opts->title);

	class_hint.res_name = (char *) opts->class_name;
	class_hint.res_class = (char *) opts->class_name;
	XSetClassHint(data->display, data->window, &class_hint);

	set_window_type(data->display, data->window);
	set_window_state(data->display, data->window);
	set_cardinal(data->display, data->window, "_NET_WM_PID", (unsigned long) getpid());

	/*
	 * Compositors that honour _NET_WM_WINDOW_OPACITY (KDE Plasma, GNOME,
	 * sway, ...) will render the window fully transparent.  Hyprland
	 * ignores the property for XWayland windows, so the launcher script
	 * installs an equivalent window rule there; see data/.
	 */
	/* Hidden by default: empty input region so clicks go through.  With
	 * --show the window is visible and has to be draggable. */
	set_input_region(data->display, data->window, opts->show, 0, 0);

	if(!opts->show)
		set_cardinal(data->display, data->window, "_NET_WM_WINDOW_OPACITY", 0);

	/*
	 * An idle bridge has nothing to mirror, so it keeps no window on the
	 * desktop: the window is mapped when a stream starts or when the user
	 * asks to see it.  Mapping it here would leave a client the compositor
	 * lists even though it shows nothing.
	 */
	data->visible = opts->show ? 1 : 0;
	data->mapped = 0;
	if(opts->show) {
		data->mapped = 1;
		XMapWindow(data->display, data->window);
	}
	XFlush(data->display);

	return data;
}

/*
 * Fits width x height inside the current quality cap, keeping the aspect
 * ratio.  Never upscales: a cap larger than the source keeps it 1:1.
 */
static void capped_size(const struct xdata *data, unsigned int width, unsigned int height,
			unsigned int *out_width, unsigned int *out_height) {
	*out_width = width;
	*out_height = height;

	if(data->max_width == 0 || data->max_height == 0)
		return;
	if(width <= data->max_width && height <= data->max_height)
		return;

	if((uint64_t) width * data->max_height <= (uint64_t) height * data->max_width) {
		/* The height is the limiting dimension. */
		*out_height = data->max_height;
		*out_width = (unsigned int) (((uint64_t) width * data->max_height +
					      height / 2) / height);
	} else {
		*out_width = data->max_width;
		*out_height = (unsigned int) (((uint64_t) height * data->max_width +
					       width / 2) / width);
	}
	if(*out_width == 0)
		*out_width = 1;
	if(*out_height == 0)
		*out_height = 1;
}

static void apply_output_size(struct xdata *data, unsigned int width, unsigned int height) {
	XWindowChanges changes;

	if(data->image && width == data->width && height == data->height)
		return;

	image_free(data);

	data->width = width;
	data->height = height;

	if(image_alloc(data, width, height) != 0) {
		fprintf(stderr, "Out of memory for a %ux%u frame\n", width, height);
		return;
	}

	changes.width = (int) width;
	changes.height = (int) height;
	XConfigureWindow(data->display, data->window, CWWidth | CWHeight, &changes);
	/* Keep the (interactive) input region in sync with the new size. */
	if(data->visible)
		set_input_region(data->display, data->window, 1, data->width, data->height);
	data->repaint = 1;
	XFlush(data->display);
}

static void set_source_size(struct xdata *data, unsigned int width, unsigned int height,
			    int swap_rb) {
	unsigned int out_width, out_height;

	data->src_width = width;
	data->src_height = height;
	data->swap_rb = swap_rb;

	capped_size(data, width, height, &out_width, &out_height);
	data->scaled = out_width != width || out_height != height;
	apply_output_size(data, out_width, out_height);
}

void xhandler_resize(struct xdata *data, unsigned int width, unsigned int height, int swap_rb) {
	if(!data || !data->display)
		return;

	if(width == 0 || height == 0 || width > 16384 || height > 16384) {
		fprintf(stderr, "Refusing a %ux%u frame (limits are 1..16384)\n", width, height);
		return;
	}

	pthread_mutex_lock(&data->lock);
	set_source_size(data, width, height, swap_rb);
	pthread_mutex_unlock(&data->lock);
}

void xhandler_set_max_size(struct xdata *data, unsigned int max_width, unsigned int max_height) {
	if(!data)
		return;

	pthread_mutex_lock(&data->lock);
	if(data->max_width == max_width && data->max_height == max_height) {
		pthread_mutex_unlock(&data->lock);
		return;
	}

	data->max_width = max_width;
	data->max_height = max_height;
	/* The capture thread applies the cap on its next upload - it may own the
	 * image while a portal stream runs - and this makes sure that upload
	 * happens even when the next frame carries no damage. */
	data->repaint = 1;
	pthread_mutex_unlock(&data->lock);
}

int xhandler_scaled(struct xdata *data) {
	int scaled;

	if(!data)
		return 0;
	pthread_mutex_lock(&data->lock);
	scaled = data->scaled;
	pthread_mutex_unlock(&data->lock);
	return scaled;
}

int xhandler_repaint_pending(struct xdata *data) {
	int repaint;

	if(!data)
		return 0;
	pthread_mutex_lock(&data->lock);
	repaint = data->repaint;
	pthread_mutex_unlock(&data->lock);
	return repaint;
}

static int upload_locked(struct xdata *data, const void *pixels, uint32_t size,
			 int32_t stride, int src_x, int src_y,
			 unsigned int width, unsigned int height, int transform) {
	int rotated;
	unsigned int out_w, out_h;

	if(!data || !data->display || stride <= 0 || !pixels)
		return -1;
	if(width == 0 || height == 0)
		return -1;

	rotated = (transform == 1 || transform == 3 ||
		   transform == 5 || transform == 7);
	out_w = rotated ? height : width;
	out_h = rotated ? width : height;

	/* Applies a quality change and keeps the window in sync with the frame. */
	set_source_size(data, out_w, out_h, data->swap_rb);

	if(data->use_shm)
		wait_slot_locked(data, &data->slots[data->back]);
	if(!data->image || !data->buffer)
		return -1;

	data->full_frame = 1;
	if(data->scaled)
		return image_convert_scaled((unsigned char *) data->buffer,
					    data->width, data->height,
					    (size_t) data->width * 4,
					    pixels, size, stride,
					    src_x, src_y, width, height,
					    data->swap_rb, transform);

	return image_convert((unsigned char *) data->buffer, data->width, data->height,
			     (size_t) data->width * 4,
			     pixels, size, stride,
			     src_x, src_y, width, height,
			     data->swap_rb, transform);
}

static int upload_damage_locked(struct xdata *data, const void *pixels, uint32_t size,
				int32_t stride, int src_x, int src_y,
				unsigned int width, unsigned int height, int transform,
				const struct frame_rect *damage, struct frame_rect *present) {
	int sx0, sy0, sx1, sy1;
	unsigned int dx0, dy0, dx1, dy1;

	if(!data || !data->display || stride <= 0 || !pixels || !damage || !present)
		return -1;
	if(width == 0 || height == 0 || damage->width == 0 || damage->height == 0)
		return -1;
	/* Only the unrotated downscale path has a simple rectangle mapping. */
	if(transform != 0)
		return -1;

	set_source_size(data, width, height, data->swap_rb);
	/* A geometry change reallocated the images; only a full upload may
	 * fill them. */
	if(data->repaint || !data->scaled || !data->image || !data->buffer)
		return -1;

	if(data->use_shm)
		wait_slot_locked(data, &data->slots[data->back]);

	sx0 = damage->x - src_x;
	sy0 = damage->y - src_y;
	sx1 = damage->x + (int) damage->width - src_x;
	sy1 = damage->y + (int) damage->height - src_y;
	if(sx0 < 0)
		sx0 = 0;
	if(sy0 < 0)
		sy0 = 0;
	if(sx1 > (int) width)
		sx1 = (int) width;
	if(sy1 > (int) height)
		sy1 = (int) height;
	if(sx1 <= sx0 || sy1 <= sy0)
		return -1;

	dx0 = (unsigned int) ((uint64_t) (unsigned int) sx0 * data->width / width);
	dy0 = (unsigned int) ((uint64_t) (unsigned int) sy0 * data->height / height);
	dx1 = (unsigned int) (((uint64_t) (unsigned int) sx1 * data->width + width - 1) / width);
	dy1 = (unsigned int) (((uint64_t) (unsigned int) sy1 * data->height + height - 1) / height);
	/* The box filter may mix in a neighbouring source pixel. */
	if(dx0 > 0)
		dx0--;
	if(dy0 > 0)
		dy0--;
	if(dx1 < data->width)
		dx1++;
	if(dy1 < data->height)
		dy1++;
	if(dx1 > data->width)
		dx1 = data->width;
	if(dy1 > data->height)
		dy1 = data->height;
	if(dx1 <= dx0 || dy1 <= dy0)
		return -1;

	if(image_convert_scaled_region((unsigned char *) data->buffer,
				       data->width, data->height,
				       (size_t) data->width * 4,
				       dx0, dy0, dx1, dy1,
				       pixels, size, stride,
				       src_x, src_y, width, height,
				       data->swap_rb, transform) != 0)
		return -1;

	data->full_frame = 0;
	present->x = (int) dx0;
	present->y = (int) dy0;
	present->width = dx1 - dx0;
	present->height = dy1 - dy0;
	return 0;
}

int xhandler_upload(struct xdata *data, const void *pixels, uint32_t size, int32_t stride,
		    int src_x, int src_y, unsigned int width, unsigned int height,
		    int transform) {
	int ret;

	if(!data)
		return -1;
	pthread_mutex_lock(&data->lock);
	ret = upload_locked(data, pixels, size, stride, src_x, src_y,
			    width, height, transform);
	pthread_mutex_unlock(&data->lock);
	return ret;
}

int xhandler_upload_damage(struct xdata *data, const void *pixels, uint32_t size,
			   int32_t stride, int src_x, int src_y,
			   unsigned int width, unsigned int height, int transform,
			   const struct frame_rect *damage, struct frame_rect *present) {
	int ret;

	if(!data)
		return -1;
	pthread_mutex_lock(&data->lock);
	ret = upload_damage_locked(data, pixels, size, stride, src_x, src_y,
				   width, height, transform, damage, present);
	pthread_mutex_unlock(&data->lock);
	return ret;
}

static void present_locked(struct xdata *data, int x, int y,
			   unsigned int width, unsigned int height) {
	int max_w, max_h;

	if(!data->image || !data->display)
		return;

	/* A new image or window size needs one full repaint; a damage rectangle
	 * computed for the previous size must not be used.  A partial upload
	 * leaves the rest of the back slot stale, so it may not be presented in
	 * full. */
	if(data->repaint && data->full_frame) {
		x = 0;
		y = 0;
		width = data->width;
		height = data->height;
	}

	max_w = (int) data->width;
	max_h = (int) data->height;

	if(x < 0) {
		unsigned int cut = (unsigned int) (-x);

		if(width <= cut)
			return;
		width -= cut;
		x = 0;
	}
	if(y < 0) {
		unsigned int cut = (unsigned int) (-y);

		if(height <= cut)
			return;
		height -= cut;
		y = 0;
	}
	if(x >= max_w || y >= max_h)
		return;
	if((int) width > max_w - x)
		width = (unsigned int) (max_w - x);
	if((int) height > max_h - y)
		height = (unsigned int) (max_h - y);
	if(width == 0 || height == 0)
		return;

	if(data->use_shm) {
		struct xshm_slot *slot = &data->slots[data->back];

		wait_slot_locked(data, slot);
		/*
		 * send_event is what makes the server report when it is done
		 * reading the segment; until then the slot must not be touched,
		 * so the next frame goes into the other one.
		 */
		XShmPutImage(data->display, data->window,
			     DefaultGC(data->display, DefaultScreen(data->display)),
			     slot->image, x, y, x, y, width, height, True);
		slot->busy = 1;
		advance_back(data);
		XFlush(data->display);
	} else {
		XPutImage(data->display, data->window,
			  DefaultGC(data->display, DefaultScreen(data->display)),
			  data->image, x, y, x, y, width, height);
		advance_back(data);
		XFlush(data->display);
	}
	if(data->repaint && data->full_frame)
		data->repaint = 0;
}

void xhandler_present(struct xdata *data, int x, int y,
		      unsigned int width, unsigned int height) {
	if(!data)
		return;
	pthread_mutex_lock(&data->lock);
	present_locked(data, x, y, width, height);
	pthread_mutex_unlock(&data->lock);
}

void xhandler_draw(struct xdata *data, const void *pixels, uint32_t size, int32_t stride,
		   int src_x, int src_y, unsigned int width, unsigned int height,
		   int transform) {
	if(!data)
		return;
	pthread_mutex_lock(&data->lock);
	if(upload_locked(data, pixels, size, stride, src_x, src_y,
			 width, height, transform) == 0)
		present_locked(data, 0, 0, data->width, data->height);
	pthread_mutex_unlock(&data->lock);
}

/*
 * An unmapped window is not on the desktop at all: the compositor lists no
 * client for it, it cannot take focus and nothing can be drawn over it.  A
 * mapped window with opacity 0 still shows up in window lists and overviews,
 * which is what a stopped or quit bridge must not leave behind.
 */
void xhandler_set_mapped(struct xdata *data, int mapped) {
	if(!data || !data->display || !data->window)
		return;

	mapped = mapped ? 1 : 0;
	pthread_mutex_lock(&data->lock);
	if(data->mapped != mapped) {
		if(mapped)
			XMapWindow(data->display, data->window);
		else
			XUnmapWindow(data->display, data->window);
		data->mapped = mapped;
		XFlush(data->display);
	}
	pthread_mutex_unlock(&data->lock);
}

void xhandler_set_visible(struct xdata *data, int visible) {
	if(!data || !data->display || !data->window)
		return;

	visible = visible ? 1 : 0;
	pthread_mutex_lock(&data->lock);
	set_cardinal(data->display, data->window, "_NET_WM_WINDOW_OPACITY",
		     visible ? 0xffffffffUL : 0);
	/* Shown windows accept the pointer so the compositor can drag them;
	 * hidden ones stay click-through. */
	set_input_region(data->display, data->window, visible, data->width, data->height);
	if(visible)
		XRaiseWindow(data->display, data->window);
	data->visible = visible;
	XFlush(data->display);
	pthread_mutex_unlock(&data->lock);
}

/* The server released a segment; the next frame can use it again. */
static void handle_shm_completion(struct xdata *data, XShmCompletionEvent *event) {
	int i;

	pthread_mutex_lock(&data->lock);
	for(i = 0; i < 2; i++) {
		if(data->slots[i].attached &&
		   (ShmSeg) data->slots[i].info.shmid == event->shmseg) {
			data->slots[i].busy = 0;
			data->shm_completions++;
			pthread_cond_broadcast(&data->presented);
		}
	}
	pthread_mutex_unlock(&data->lock);
}

void xhandler_routine(struct xdata *data) {
	if(!data || !data->display)
		return;

	while(XPending(data->display)) {
		XEvent ev;

		XNextEvent(data->display, &ev);
		if(data->use_shm && ev.type == data->shm_event_base) {
			handle_shm_completion(data, (XShmCompletionEvent *) &ev);
		} else if(ev.type == Expose) {
			/* The server discarded the window contents (unmap, no
			 * backing store): the next frame must repaint in full. */
			pthread_mutex_lock(&data->lock);
			data->repaint = 1;
			pthread_mutex_unlock(&data->lock);
		}
	}
}

void xhandler_destroy(struct xdata *data) {
	if(!data)
		return;

	image_free(data);
	if(data->display) {
		if(data->window)
			XDestroyWindow(data->display, data->window);
		XCloseDisplay(data->display);
	}
	pthread_cond_destroy(&data->presented);
	pthread_mutex_destroy(&data->lock);
	free(data);
}
