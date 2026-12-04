#include "HaikuDirectPresent.h"
#include "HaikuCompositor.h"
#include "WaylandServer.h"

#include <wayland-server-core.h>

#include <algorithm>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>

#include <AutoLocker.h>
#include <OS.h>


// A window that has just moved leaves the strip it came off behind for the
// window system to repaint, and a program presenting into the screen many
// times a frame outruns that repaint. While it moves, frames go through the
// window system instead (as BGLView's do).
static const bigtime_t kSettleAfterMove = 250000;
// DirectConnected() has to return within half a second, or app_server gives
// the window up.
static const bigtime_t kCopiesTimeout = 200000;

pthread_mutex_t HaikuDirectPresent::sListLock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t HaikuDirectPresent::sListChanged = PTHREAD_COND_INITIALIZER;
static std::vector<HaikuDirectPresent*> sList;


class PthreadLocker {
	pthread_mutex_t *fMutex;
public:
	PthreadLocker(pthread_mutex_t *mutex): fMutex(mutex) {pthread_mutex_lock(fMutex);}
	~PthreadLocker() {pthread_mutex_unlock(fMutex);}
};


static bool trace_enabled()
{
	static const bool enabled = getenv("HAIWAY_DIRECT_TRACE") != NULL;
	return enabled;
}


/*static*/ bool HaikuDirectPresent::WindowsEnabled()
{
	static const bool enabled = [] {
		const char *value = getenv("HAIWAY_DIRECT_WINDOWS");
		if (value != NULL)
			return strcmp(value, "0") != 0;
		// the GPU whose Vulkan driver presents into the screen (honeykrisp
		// on apple_agx); elsewhere windows stay ordinary ones
		return access("/dev/graphics/apple_agx/0", F_OK) == 0;
	}();
	return enabled;
}


HaikuDirectPresent::HaikuDirectPresent(BDirectWindow *window):
	fWindow(window),
	fUsers(0),
	fListed(true),
	fInfo((direct_buffer_info*)calloc(1, DIRECT_BUFFER_INFO_AREA_SIZE)),
	fConnected(false),
	fLastMove(0),
	fAttached(0),
	fFormats(0),
	fEligible(false),
	fWidth(0),
	fHeight(0),
	fHeld(false),
	fCopies(0),
	fPresentedDirectly(false),
	fPresentedCount(0),
	fPresentedChanged(false),
	fLastStaleMark(0)
{
	pthread_mutex_init(&fLock, NULL);
	pthread_mutex_init(&fCopiesLock, NULL);
	pthread_cond_init(&fCopiesDone, NULL);

	PthreadLocker lock(&sListLock);
	sList.push_back(this);
}


HaikuDirectPresent::~HaikuDirectPresent()
{
	{
		// no one finds it from now on; wait for those that did (a present
		// between target() and presented() among them)
		PthreadLocker lock(&sListLock);
		auto it = std::find(sList.begin(), sList.end(), this);
		if (it != sList.end())
			sList.erase(it);
		fListed = false;
		while (fUsers > 0)
			pthread_cond_wait(&sListChanged, &sListLock);
	}
	_WaitForCopies();

	pthread_cond_destroy(&fCopiesDone);
	pthread_mutex_destroy(&fCopiesLock);
	pthread_mutex_destroy(&fLock);
	free(fInfo);
}


/*!	What the window system says about the window. It moves the window as soon
	as this returns, so a copy on its way has to have landed first.
*/
void HaikuDirectPresent::Connected(direct_buffer_info *info)
{
	if (info == NULL)
		return;

	PthreadLocker lock(&fLock);
	_WaitForCopies();
	switch (info->buffer_state & B_DIRECT_MODE_MASK) {
		case B_DIRECT_START:
		case B_DIRECT_MODIFY:
			memcpy(fInfo, info, DIRECT_BUFFER_INFO_AREA_SIZE);
			fConnected = true;
			if ((info->buffer_state & (B_BUFFER_MOVED | B_BUFFER_RESIZED)) != 0)
				fLastMove = system_time();
			fPresentedChanged = true;
			break;
		case B_DIRECT_STOP:
			fConnected = false;
			break;
	}

	if (trace_enabled()) {
		fprintf(stderr, "wayland direct: DirectConnected: state %#x, %" B_PRIu32
			" clips, window %d,%d-%d,%d, scale %" B_PRIu32 ", bpr %" B_PRId32
			", format %#x\n", info->buffer_state, info->clip_list_count,
			(int)info->window_bounds.left, (int)info->window_bounds.top,
			(int)info->window_bounds.right, (int)info->window_bounds.bottom,
			info->device_scale, info->bytes_per_row, info->pixel_format);
	}
}


void HaikuDirectPresent::SurfaceCommitted(BRect viewFrame, bool eligible, uint32 width, uint32 height)
{
	PthreadLocker lock(&fLock);
	fViewFrame = viewFrame;
	fEligible = eligible;
	fWidth = width;
	fHeight = height;
}


void HaikuDirectPresent::SurfaceGone()
{
	PthreadLocker lock(&fLock);
	fEligible = false;
	fPresentedDirectly = false;
}


bool HaikuDirectPresent::PresentedDirectly() const
{
	return fPresentedDirectly;
}


//! Waits for the GPU to finish the copies on their way. fLock is held.
void HaikuDirectPresent::_WaitForCopies()
{
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_nsec += (kCopiesTimeout % 1000000) * 1000;
	deadline.tv_sec += kCopiesTimeout / 1000000 + deadline.tv_nsec / 1000000000;
	deadline.tv_nsec %= 1000000000;

	PthreadLocker lock(&fCopiesLock);
	while (fCopies > 0) {
		if (pthread_cond_timedwait(&fCopiesDone, &fCopiesLock, &deadline) == ETIMEDOUT)
			break;
	}
}


/*!	Where the frame goes, in frame buffer pixels: the surface's view, placed as
	the window system enlarges what is drawn in the window, clipped to what
	can be seen of it. fLock is held.
*/
bool HaikuDirectPresent::_FillTarget(uint32 width, uint32 height, haiku_wl_direct_target *target)
{
	if (fAttached <= 0 || !fConnected || !fEligible
		|| width != fWidth || height != fHeight
		|| (fInfo->buffer_state & B_DIRECT_MODE_MASK) == B_DIRECT_STOP
		|| fInfo->bits == NULL || fInfo->bytes_per_row == 0
		|| (fInfo->pixel_format != B_RGB32 && fInfo->pixel_format != B_RGBA32
			&& !(fInfo->pixel_format == B_RGB30
				&& (fFormats & HAIKU_WL_DIRECT_FORMAT_RGB30) != 0))
		|| fInfo->clip_list_count == 0
		|| system_time() - fLastMove < kSettleAfterMove)
		return false;

	const uint32 deviceScale = fInfo->device_scale;
	const float scale = deviceScale > 100 ? deviceScale / 100.0f : 1.0f;
	const int32 left = fInfo->window_bounds.left + (int32)floorf(fViewFrame.left * scale);
	const int32 top = fInfo->window_bounds.top + (int32)floorf(fViewFrame.top * scale);
	const int32 right = fInfo->window_bounds.left + (int32)floorf((fViewFrame.right + 1) * scale) - 1;
	const int32 bottom = fInfo->window_bounds.top + (int32)floorf((fViewFrame.bottom + 1) * scale) - 1;
	if (right < left || bottom < top)
		return false;

	uint32 count = 0;
	for (uint32 i = 0; i < fInfo->clip_list_count; i++) {
		const clipping_rect &clip = fInfo->clip_list[i];
		const int32 l = std::max(clip.left, left);
		const int32 t = std::max(clip.top, top);
		const int32 r = std::min(clip.right, right);
		const int32 b = std::min(clip.bottom, bottom);
		if (r < l || b < t)
			continue;
		if (count == HAIKU_WL_DIRECT_MAX_RECTS)
			return false;
		target->rects[count * 4 + 0] = l;
		target->rects[count * 4 + 1] = t;
		target->rects[count * 4 + 2] = r;
		target->rects[count * 4 + 3] = b;
		count++;
	}
	if (count == 0)
		return false;

	target->origin_x = left;
	target->origin_y = top;
	target->dest_width = right - left + 1;
	target->dest_height = bottom - top + 1;
	target->filter = (deviceScale % 100) != 0;
	target->front_bytes_per_row = fInfo->bytes_per_row;
	target->rect_count = count;

	fPresentedChanged = fPresentedChanged || count != fPresentedCount
		|| memcmp(fPresentedRects, target->rects, sizeof(int32) * 4 * count) != 0;
	memcpy(fPresentedRects, target->rects, sizeof(int32) * 4 * count);
	fPresentedCount = count;
	return true;
}


/*!	The window system draws into a copy of the screen of its own and copies
	that to the frame buffer; the frame went into the frame buffer only. Told
	so, it takes those pixels from the frame buffer when it moves the window
	or reads the screen instead of using its copy. Once a display frame, or
	at once when what can be seen of the window changed; never waiting for
	the window, whose thread may be waiting for the server.
*/
void HaikuDirectPresent::_MarkStale()
{
	const bigtime_t now = system_time();
	clipping_rect rects[HAIKU_WL_DIRECT_MAX_RECTS];
	uint32 count;
	{
		PthreadLocker lock(&fLock);
		if (fInfo->drawing_bits_area < 0
			|| (!fPresentedChanged && now - fLastStaleMark < 16000))
			return;
		count = fPresentedCount;
		memcpy(rects, fPresentedRects, sizeof(clipping_rect) * count);
	}
	if (fWindow->LockWithTimeout(0) != B_OK)
		return;
	fWindow->MarkDrawingBitsStale(rects, count);
	fWindow->Unlock();

	PthreadLocker lock(&fLock);
	fPresentedChanged = false;
	fLastStaleMark = now;
}


//#pragma mark - haiku_wl_direct_api


/*static*/ HaikuDirectPresent *HaikuDirectPresent::_Acquire(void *handle)
{
	PthreadLocker lock(&sListLock);
	for (HaikuDirectPresent *present: sList) {
		if (present == handle) {
			present->fUsers++;
			return present;
		}
	}
	return NULL;
}


/*static*/ void HaikuDirectPresent::_Release(HaikuDirectPresent *self)
{
	PthreadLocker lock(&sListLock);
	self->fUsers--;
	pthread_cond_broadcast(&sListChanged);
}


/*static*/ void *HaikuDirectPresent::_Attach(void *display, uint32_t surfaceId, uint32_t formats)
{
	if (WaylandServerExiting())
		return NULL;

	HaikuDirectPresent *present = NULL;
	gServerHandler.LockLooper();
	struct wl_client *client = WaylandClientForDisplay(display);
	struct wl_resource *resource = client != NULL ? wl_client_get_object(client, surfaceId) : NULL;
	if (resource != NULL && strcmp(wl_resource_get_class(resource), "wl_surface") == 0) {
		HaikuSurface *surface = HaikuSurface::FromResource(resource);
		if (surface != NULL)
			present = _Acquire(surface->DirectPresent());
	}
	gServerHandler.UnlockLooper();
	if (present == NULL)
		return NULL;

	{
		PthreadLocker lock(&present->fLock);
		present->fAttached++;
		present->fFormats = formats;
	}
	_Release(present);
	if (trace_enabled())
		fprintf(stderr, "wayland direct: surface %" B_PRIu32 " attached\n", surfaceId);
	return present;
}


/*static*/ void HaikuDirectPresent::_Detach(void *handle)
{
	HaikuDirectPresent *self = _Acquire(handle);
	if (self == NULL)
		return;
	{
		PthreadLocker lock(&self->fLock);
		self->fAttached--;
		if (self->fAttached <= 0)
			self->fPresentedDirectly = false;
	}
	_Release(self);
}


/*static*/ bool HaikuDirectPresent::_Target(void *handle, uint32_t width, uint32_t height, haiku_wl_direct_target *target)
{
	HaikuDirectPresent *self = _Acquire(handle);
	if (self == NULL)
		return false;

	pthread_mutex_lock(&self->fLock);
	if (!self->_FillTarget(width, height, target)) {
		if (trace_enabled() && self->fPresentedDirectly) {
			fprintf(stderr, "wayland direct: not into the screen: attached %"
				B_PRId32 ", connected %d, eligible %d, %ux%u for %ux%u, %" B_PRIu32
				" clips, since move %" B_PRIdBIGTIME " us\n", self->fAttached,
				self->fConnected, self->fEligible, (unsigned)width,
				(unsigned)height, (unsigned)self->fWidth, (unsigned)self->fHeight,
				self->fInfo->clip_list_count, system_time() - self->fLastMove);
		}
		self->fPresentedDirectly = false;
		pthread_mutex_unlock(&self->fLock);
		_Release(self);
		return false;
	}
	// held, and a user, until _Presented()
	self->fHeld = true;
	return true;
}


/*static*/ void HaikuDirectPresent::_Presented(void *handle, int result)
{
	// _Target() returned true: the handle is held (and a user) since, so it
	// is still there, also when its window is going away
	HaikuDirectPresent *self = (HaikuDirectPresent*)handle;
	if (self == NULL || !self->fHeld)
		return;

	self->fPresentedDirectly = result != HAIKU_WL_DIRECT_NOT_PRESENTED;
	if (result == HAIKU_WL_DIRECT_PRESENTED_ASYNC) {
		PthreadLocker lock(&self->fCopiesLock);
		self->fCopies++;
	}
	self->fHeld = false;
	pthread_mutex_unlock(&self->fLock);

	if (result != HAIKU_WL_DIRECT_NOT_PRESENTED)
		self->_MarkStale();
	_Release(self);
}


/*static*/ void HaikuDirectPresent::_Completed(void *handle)
{
	HaikuDirectPresent *self = _Acquire(handle);
	if (self == NULL)
		return;
	{
		PthreadLocker lock(&self->fCopiesLock);
		if (self->fCopies > 0)
			self->fCopies--;
		pthread_cond_broadcast(&self->fCopiesDone);
	}
	_Release(self);
}


/*static*/ const struct haiku_wl_direct_api *HaikuDirectPresent::Api()
{
	static const struct haiku_wl_direct_api api = {
		HAIKU_WL_DIRECT_API_VERSION,
		_Attach,
		_Detach,
		_Target,
		_Presented,
		_Completed,
	};
	return &api;
}


extern "C" __attribute__((visibility("default"))) const struct haiku_wl_direct_api *
haiku_wl_direct_api(void)
{
	return HaikuDirectPresent::Api();
}
