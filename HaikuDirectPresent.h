#pragma once

#include <DirectWindow.h>
#include <DirectWindowPrivate.h>
#include <pthread.h>

#include "haiku_wl_direct.h"


/*	A toplevel window whose frames a client's Vulkan driver puts straight into
	the screen (haiku_wl_direct.h): what the window system says about the
	window (its BDirectWindow connection), where the surface is in it, and the
	copies of the GPU on their way, which the window system waits for before
	it moves the window. One for each direct window, made and deleted with it.
*/
class HaikuDirectPresent {
public:
	// Whether toplevels are made direct windows: HAIWAY_DIRECT_WINDOWS=1 or
	// 0, else where a Vulkan driver presents this way (the M1's GPU).
	static bool WindowsEnabled();

	HaikuDirectPresent(BDirectWindow *window);
	~HaikuDirectPresent();

	// the window's direct daemon thread
	void Connected(direct_buffer_info *info);

	// the "wayland" looper (the server locked): the root surface as its last
	// commit left it (its view in window coordinates, whether its frames can
	// go into the screen as they are, its buffer's size), and whether that
	// commit's frame went into the screen (then it is not drawn again)
	void SurfaceCommitted(BRect viewFrame, bool eligible, uint32 width, uint32 height);
	void SurfaceGone();
	bool PresentedDirectly() const;

	static const struct haiku_wl_direct_api *Api();

private:
	static HaikuDirectPresent *_Acquire(void *handle);
	static void _Release(HaikuDirectPresent *self);

	static void *_Attach(void *display, uint32_t surfaceId, uint32_t formats);
	static void _Detach(void *handle);
	static bool _Target(void *handle, uint32_t width, uint32_t height, haiku_wl_direct_target *target);
	static void _Presented(void *handle, int result);
	static void _Completed(void *handle);

	bool _FillTarget(uint32 width, uint32 height, haiku_wl_direct_target *target);
	void _MarkStale();
	void _WaitForCopies();

private:
	static pthread_mutex_t sListLock;
	static pthread_cond_t sListChanged;

	BDirectWindow *fWindow;
	int32 fUsers;
	bool fListed;

	// what the window system and the surface said; held from _Target to
	// _Presented
	pthread_mutex_t fLock;
	direct_buffer_info *fInfo;
	bool fConnected;
	bigtime_t fLastMove;
	int32 fAttached;
	uint32 fFormats;
	BRect fViewFrame;
	bool fEligible;
	uint32 fWidth, fHeight;
	bool fHeld;

	// copies the GPU has not finished
	pthread_mutex_t fCopiesLock;
	pthread_cond_t fCopiesDone;
	int32 fCopies;

	// the frames that went into the screen
	volatile bool fPresentedDirectly;
	clipping_rect fPresentedRects[HAIKU_WL_DIRECT_MAX_RECTS];
	uint32 fPresentedCount;
	bool fPresentedChanged;
	bigtime_t fLastStaleMark;
};
