#include "HaikuCompositor.h"
#include "HaikuSubcompositor.h"
#include "HaikuShm.h"
#include "HaikuDirectPresent.h"
#include "HaikuXdgSurface.h"
#include "HaikuXdgToplevel.h"
#include "HaikuXdgPopup.h"
#include "HaikuSeat.h"
#include "Wayland.h"
#include "WaylandEnv.h"
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <stdio.h>
#include <bit>

#include "AppKitPtrs.h"
#include <Application.h>
#include <View.h>
#include <Window.h>
#include <Bitmap.h>
#include <Region.h>
#include <Cursor.h>
#include <Screen.h>
#include <OS.h>

#include <algorithm>
#include <vector>

extern const struct wl_interface wl_compositor_interface;


#define COMPOSITOR_VERSION 4

static void Assert(bool cond) {if (!cond) abort();}


//#pragma mark - HaikuRegion

class HaikuRegion: public WlRegion {
private:
	BRegion fRegion;

public:
	virtual ~HaikuRegion() = default;
	static HaikuRegion *FromResource(struct wl_resource *resource) {return (HaikuRegion*)WlResource::FromResource(resource);}

	const BRegion &Region() {return fRegion;}

	void HandleAdd(int32_t x, int32_t y, int32_t width, int32_t height) final;
	void HandleSubtract(int32_t x, int32_t y, int32_t width, int32_t height) final;
};

void HaikuRegion::HandleAdd(int32_t x, int32_t y, int32_t width, int32_t height)
{
	width = std::min(width, 1 << 24);
	height = std::min(height, 1 << 24);
	fRegion.Include(BRect(x, y, x + width - 1, y + height - 1));
}

void HaikuRegion::HandleSubtract(int32_t x, int32_t y, int32_t width, int32_t height)
{
	width = std::min(width, 1 << 24);
	height = std::min(height, 1 << 24);
	fRegion.Exclude(BRect(x, y, x + width - 1, y + height - 1));
}


//#pragma mark - HaikuCompositor

class HaikuCompositor: public WlCompositor {
protected:
	virtual ~HaikuCompositor() = default;

public:
	void HandleCreateSurface(uint32_t id) override;
	void HandleCreateRegion(uint32_t id) override;
};


HaikuCompositorGlobal *HaikuCompositorGlobal::Create(struct wl_display *display)
{
	ObjectDeleter<HaikuCompositorGlobal> global(new(std::nothrow) HaikuCompositorGlobal());
	if (!global.IsSet()) return NULL;
	if (!global->Init(display, &wl_compositor_interface, COMPOSITOR_VERSION)) return NULL;
	return global.Detach();
}

void HaikuCompositorGlobal::Bind(struct wl_client *wl_client, uint32_t version, uint32_t id)
{
	HaikuCompositor *manager = new(std::nothrow) HaikuCompositor();
	if (manager == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	if (!manager->Init(wl_client, version, id)) {
		return;
	}
}


void HaikuCompositor::HandleCreateSurface(uint32_t id)
{
	HaikuSurface *surface = HaikuSurface::Create(Client(), Version(), id);
}

void HaikuCompositor::HandleCreateRegion(uint32_t id)
{
	HaikuRegion *region = new(std::nothrow) HaikuRegion();
	if (region == NULL) {
		wl_client_post_no_memory(Client());
		return;
	}
	if (!region->Init(Client(), Version(), id)) {
		return;
	}
}


//#pragma mark - WaylandView

//#pragma mark - FrameClock

/*	Frame callbacks tell a client when to draw its next frame. They went out
	from the windows' Pulse(), a 60 Hz timer that drifts against the
	display, so presents paced by them (Vulkan's FIFO mode, GTK, Firefox)
	now and then doubled or skipped a frame. Now a surface that commits with
	frame callbacks has them sent at the display's next vertical blank, from
	one thread for all surfaces. Without blanks (the display is off, or the
	driver has none) it ticks at 60 Hz instead.
	HAIWAY_FRAME_CLOCK=pulse goes back to Pulse().
*/
class FrameClock {
public:
	// with the server locked
	static void Request(HaikuSurface *surface);
	static void Forget(HaikuSurface *surface);
	static bool Enabled();

private:
	static status_t Thread(void *);

	static std::vector<HaikuSurface*> sPending;
	static sem_id sSem;
	static thread_id sThread;
};

std::vector<HaikuSurface*> FrameClock::sPending;
sem_id FrameClock::sSem = -1;
thread_id FrameClock::sThread = -1;


bool FrameClock::Enabled()
{
	static const bool enabled = [] {
		const char *value = getenv("HAIWAY_FRAME_CLOCK");
		return value == NULL || strcmp(value, "pulse") != 0;
	}();
	return enabled;
}


void FrameClock::Request(HaikuSurface *surface)
{
	if (std::find(sPending.begin(), sPending.end(), surface) != sPending.end())
		return;
	sPending.push_back(surface);
	if (sPending.size() > 1)
		return;
	if (sThread < 0) {
		sSem = create_sem(0, "wayland frame clock");
		sThread = spawn_thread(Thread, "wayland frame clock", B_DISPLAY_PRIORITY, NULL);
		if (sSem < 0 || sThread < 0)
			return;
		resume_thread(sThread);
	}
	release_sem_etc(sSem, 1, B_DO_NOT_RESCHEDULE);
}


void FrameClock::Forget(HaikuSurface *surface)
{
	auto it = std::find(sPending.begin(), sPending.end(), surface);
	if (it != sPending.end())
		sPending.erase(it);
}


status_t FrameClock::Thread(void *)
{
	const bigtime_t kTick = 1000000 / 60;
	BScreen screen(B_MAIN_SCREEN_ID);
	bigtime_t nextTick = system_time();
	for (;;) {
		if (acquire_sem(sSem) != B_OK)
			break;
		if (screen.WaitForRetrace(50000) == B_OK) {
			nextTick = system_time() + kTick;
		} else {
			// no blanks to be had: the old pace
			nextTick = std::max(nextTick + kTick, system_time());
			snooze_until(nextTick, B_SYSTEM_TIMEBASE);
		}

		std::vector<HaikuSurface*> surfaces;
		gServerHandler.LockLooper();
		surfaces.swap(sPending);
		for (HaikuSurface *surface : surfaces)
			surface->CallFrameCallbacks();
		gServerHandler.UnlockLooper();
	}
	return B_OK;
}


class WaylandView: public BView {
private:
	friend class HaikuSurface;

	HaikuSurface *fSurface;
	uint32 fOldMouseBtns = 0;
	bool fFramerateLimitDisabled = false;
	WaylandEnv *fActiveWlEnv {};

public:
	WaylandView(HaikuSurface *surface);
	virtual ~WaylandView();

	HaikuSurface *Surface() {return fSurface;}

	void RemoveDescendantsAndSelf();

	void WindowActivated(bool active) final;
	void MessageReceived(BMessage *msg) final;
	void Draw(BRect dirty);
	void Pulse(void);
};


WaylandView::WaylandView(HaikuSurface *surface):
	BView(BRect(), "WaylandView", B_FOLLOW_NONE, B_WILL_DRAW | B_TRANSPARENT_BACKGROUND | B_INPUT_METHOD_AWARE | B_PULSE_NEEDED),
	fSurface(surface)
{
	SetViewColor(B_TRANSPARENT_COLOR);

	char *envValue = getenv("HAIWAY_FRAMERATE_LIMIT");
	if (envValue != NULL) {
		fFramerateLimitDisabled = (strcmp(envValue, "disabled") == 0);
		if (fFramerateLimitDisabled) {
			SetFlags(Flags() & ~B_PULSE_NEEDED);
			fprintf(stderr, "Frame rate limiting disabled\n");
		}
	}
}

WaylandView::~WaylandView()
{
	if (fSurface != NULL) {
		debugger("[!] ~WaylandView: bad deletion");
	}
}

void WaylandView::RemoveDescendantsAndSelf()
{
	while (BView* child = ChildAt(0)) {
		WaylandView* view = dynamic_cast<WaylandView*>(child);
		view->RemoveDescendantsAndSelf();
	}

	if (fActiveWlEnv != NULL)
		WaylandEnv::Wait(&fActiveWlEnv, Looper());
	RemoveSelf();
}

void WaylandView::WindowActivated(bool active)
{
	WaylandEnv wlEnv(this, &fActiveWlEnv);
	HaikuSeatGlobal *seat = HaikuGetSeat(fSurface->Client());
	if (seat == NULL) return;

	if (fSurface->Subsurface() != NULL) {
		return;
	}

	seat->SetKeyboardFocus(fSurface, active);
}

void WaylandView::MessageReceived(BMessage *msg)
{
	{
		WaylandEnv wlEnv(this, &fActiveWlEnv);
		HaikuSeatGlobal *seat = HaikuGetSeat(fSurface->Client());
		if (seat != NULL) {
			bool isPointerMessage = true;
			BPoint where;
			if (msg->WasDropped()) {
				where = msg->DropPoint();
				AppKitPtrs::LockedPtr(this)->ConvertFromScreen(&where);
			} else if (msg->FindPoint("be:view_where", &where) < B_OK) {
				isPointerMessage = false;
			}
			HaikuSurface *surface = fSurface;
			while (isPointerMessage && !surface->InputRgnContains(where) && surface->Subsurface() != NULL) {
				surface = surface->Subsurface()->Parent();
			}
			if (surface != fSurface) {
				BPoint offset = AppKitPtrs::LockedPtr(fSurface->View())->Frame().LeftTop() - AppKitPtrs::LockedPtr(surface->View())->Frame().LeftTop();
				msg->ReplacePoint("be:view_where", where + offset);
			}
			if (seat->MessageReceived(surface, msg)) {
				return;
			}
		}
	}
	BView::MessageReceived(msg);
}

void WaylandView::Draw(BRect dirty)
{
	WaylandEnv wlEnv(this, &fActiveWlEnv);

	BBitmap *bmp = fSurface->Bitmap();
	if (bmp != NULL) {
		auto viewLocked = AppKitPtrs::LockedPtr(this);
		drawing_mode mode;
		switch (bmp->ColorSpace()) {
			case B_RGBA64:
			case B_RGBA32:
			case B_RGBA15:
			case B_RGBA64_BIG:
			case B_RGBA32_BIG:
			case B_RGBA15_BIG:
				mode = B_OP_ALPHA;
				break;
			default:
				mode = B_OP_COPY;
				break;
		}
		// A buffer drawn at a higher density (wl_surface.set_buffer_scale)
		// covers its size divided by the scale: filtered down where the
		// desktop's density is lower, one to one where it is the same.
		const int32_t scale = fSurface->BufferScale();
		BRect bitmapRect = bmp->Bounds();
		BRect viewRect(0, 0, (bitmapRect.Width() + 1) / scale - 1, (bitmapRect.Height() + 1) / scale - 1);
		// wp_viewporter: without a source the whole buffer is shown,
		// without a destination the surface is as large as the source
		const auto &viewportSrc = fSurface->fState.viewportSrc;
		const auto &viewportDst = fSurface->fState.viewportDst;
		if (viewportSrc.IsValid()) {
			// in surface coordinates, before the buffer scale
			bitmapRect = BRect(viewportSrc.x * scale, viewportSrc.y * scale, (viewportSrc.x + viewportSrc.width) * scale - 1, (viewportSrc.y + viewportSrc.height) * scale - 1);
			viewRect = BRect(0, 0, viewportSrc.width - 1, viewportSrc.height - 1);
		}
		if (viewportDst.IsValid())
			viewRect = BRect(0, 0, viewportDst.width - 1, viewportDst.height - 1);
		const bool scaled = bitmapRect.Width() != viewRect.Width() || bitmapRect.Height() != viewRect.Height();
		const uint32 options = scaled ? B_FILTER_BITMAP_BILINEAR : 0;
		if (mode == B_OP_ALPHA && fSurface->fState.opaqueRgn.has_value()) {
			viewLocked->ConstrainClippingRegion(&fSurface->fState.opaqueRgn.value());
			viewLocked->SetDrawingMode(B_OP_COPY);
			viewLocked->DrawBitmap(bmp, bitmapRect, viewRect, options);
			BRegion remaining = viewLocked->Bounds();
			remaining.Exclude(&fSurface->fState.opaqueRgn.value());
			viewLocked->ConstrainClippingRegion(&remaining);
		}
		viewLocked->SetDrawingMode(mode);
		viewLocked->DrawBitmap(bmp, bitmapRect, viewRect, options);
	}

	if (fSurface && fFramerateLimitDisabled)
		fSurface->CallFrameCallbacks();
}

void WaylandView::Pulse(void)
{
	if (fSurface && !fFramerateLimitDisabled && !FrameClock::Enabled())
		fSurface->CallFrameCallbacks();
}

//#pragma mark - HaikuSurface

HaikuSurface::FrameCallback *HaikuSurface::FrameCallback::Create(struct wl_client *client, uint32_t version, uint32_t id)
{
	FrameCallback *callback = new(std::nothrow) FrameCallback();
	if (!callback->Init(client, version, id)) {
		return NULL;
	}
	return callback;
}

HaikuSurface *HaikuSurface::Create(struct wl_client *client, uint32_t version, uint32_t id)
{
	HaikuSurface *surface = new(std::nothrow) HaikuSurface();
	if (!surface->Init(client, version, id)) {
		return NULL;
	}
	return surface;
}

HaikuSurface::~HaikuSurface()
{
	FrameClock::Forget(this);
	SetDirectPresent(NULL);

	HaikuSeatGlobal *seat = HaikuGetSeat(Client());
	if (seat != NULL) {
		seat->SetPointerFocus(this, false, BMessage());
		seat->SetKeyboardFocus(this, false);
	}

	if (fView != NULL) {
		Detach();
	}

	for (HaikuSubsurface *subsurface = SurfaceList().First(); subsurface != NULL; subsurface = SurfaceList().GetNext(subsurface)) {
		subsurface->fParent = NULL;
	}
}

BSize HaikuSurface::Size() const
{
	if (fState.viewportDst.IsValid()) {
		return BSize(fState.viewportDst.width - 1, fState.viewportDst.height - 1);
	}
	if (fState.viewportSrc.IsValid()) {
		return BSize(fState.viewportSrc.width - 1, fState.viewportSrc.height - 1);
	}
	if (Bitmap() != NULL) {
		const int32_t scale = BufferScale();
		return BSize((Bitmap()->Bounds().Width() + 1) / scale - 1, (Bitmap()->Bounds().Height() + 1) / scale - 1);
	}
	return BSize(-1, -1);
}

void HaikuSurface::AttachWindow(BWindow *window)
{
	Assert(fView == NULL);

	fView = new WaylandView(this);
	window->AddChild(fView);
	fView->MakeFocus();
}

void HaikuSurface::AttachView(BView *view)
{
	if (view == NULL) {
		fprintf(stderr, "[!] HaikuSurface::AttachView(): view == NULL\n");
		return;
	}
	fView = new WaylandView(this);
	view->AddChild(fView);
}

void HaikuSurface::AttachViewsToEarlierSubsurfaces()
{
	if (fView == NULL) {
		fprintf(stderr, "[!] HaikuSurface::AttachViewsToEarlierSubsurfaces(): fView == NULL\n");
		return;
	}
	for (HaikuSubsurface *subsurface = SurfaceList().First(); subsurface != NULL; subsurface = SurfaceList().GetNext(subsurface)) {
		subsurface->Surface()->AttachView(fView);
	}
}

void HaikuSurface::Detach()
{
	if (fView == NULL) {
		return;
	}

	fView->LockLooper();
	BLooper *looper = fView->Looper();
	fView->RemoveDescendantsAndSelf();

	fView->fSurface = NULL;
	delete fView;
	fView = NULL;

	if (looper != NULL) {
		looper->Unlock();
	}
}

void HaikuSurface::Invalidate()
{
	if (fView == NULL) {
		return;
	}
	auto viewLocked = AppKitPtrs::LockedPtr(fView);
	if (fSubsurface != NULL) {
		viewLocked->Invalidate();
	} else {
		viewLocked->Invalidate(&fDirty);
	}
	fDirty.MakeEmpty();
}

void HaikuSurface::CallFrameCallbacks()
{
	while (!fState.frameCallbacks.IsEmpty()) {
		FrameCallback *callback = fState.frameCallbacks.RemoveHead();
		callback->SendDone(system_time()/1000);
		callback->Destroy();
	}
}

void HaikuSurface::SetHook(Hook *hook)
{
	if (hook != NULL) {hook->fBase = this;}
	fHook.SetTo(hook);
}


void HaikuSurface::SetViewportSrc(float x, float y, float width, float height)
{
	fPendingState.viewportSrc = {x, y, width, height};
	fPendingFields |= (1 << fieldViewport);
}

void HaikuSurface::SetViewportDst(int32_t width, int32_t height)
{
	fPendingState.viewportDst = {width, height};
	fPendingFields |= (1 << fieldViewport);
}

void HaikuSurface::HandleAttach(struct wl_resource *buffer_resource, int32_t dx, int32_t dy)
{
	fPendingState.buffer = HaikuShmBuffer::FromResource(buffer_resource);
	fPendingState.dx = dx;
	fPendingState.dy = dy;
	fPendingFields |= (1 << fieldBuffer) | (1 << fieldOffset);
}

void HaikuSurface::HandleDamage(int32_t x, int32_t y, int32_t width, int32_t height)
{
	width = std::min(width, 1 << 24);
	height = std::min(height, 1 << 24);
	fDirty.Include(BRect(x, y, x + width - 1, y + height - 1));
}

void HaikuSurface::HandleFrame(uint32_t callback_id)
{
	fPendingState.frameCallbacks.Insert(FrameCallback::Create(Client(), 1, callback_id));
	fPendingFields |= (1 << fieldFrameCallbacks);
}

void HaikuSurface::HandleSetOpaqueRegion(struct wl_resource *region_resource)
{
	if (region_resource == NULL) {
		fPendingState.opaqueRgn.reset();
	} else {
		fPendingState.opaqueRgn.emplace(HaikuRegion::FromResource(region_resource)->Region());
	}
	fPendingFields |= (1 << fieldOpaqueRgn);
}

void HaikuSurface::HandleSetInputRegion(struct wl_resource *region_resource)
{
	if (region_resource == NULL) {
		fPendingState.inputRgn.reset();
	} else {
		fPendingState.inputRgn.emplace(HaikuRegion::FromResource(region_resource)->Region());
	}
	fPendingFields |= (1 << fieldInputRgn);
}

void HaikuSurface::HandleCommit()
{
	//printf("HaikuSurface::HandleCommit()\n");

	for (;;) {
		uint32 field = std::countr_zero(fPendingFields);
		if (field >= 32) {
			break;
		}
		fPendingFields &= ~(1U << field);
		switch (field) {
			case fieldBuffer:
				if (fState.buffer != NULL && fState.buffer != fPendingState.buffer) {
					fState.buffer->SendRelease();
				}
				fState.buffer = fPendingState.buffer;
				break;
			case fieldOffset:
				fState.dx = fPendingState.dx;
				fState.dy = fPendingState.dy;
				break;
			case fieldTransform:
				fState.transform = fPendingState.transform;
				break;
			case fieldScale:
				fState.scale = fPendingState.scale;
				break;
			case fieldOpaqueRgn:
				fState.opaqueRgn = std::move(fPendingState.opaqueRgn);
				break;
			case fieldInputRgn:
				fState.inputRgn = std::move(fPendingState.inputRgn);
				break;
			case fieldFrameCallbacks:
				fState.frameCallbacks.TakeFrom(&fPendingState.frameCallbacks);
				break;
			case fieldViewport:
				fState.viewportSrc = fPendingState.viewportSrc;
				fState.viewportDst = fPendingState.viewportDst;
				break;
		}
	}

	// A frame a client's GPU put into the screen itself (a direct window,
	// haiku_wl_direct.h) is not drawn again: its buffer holds the same
	// frame, drawn when the window system asks (an uncovered window).
	const bool presentedDirectly = fDirect != NULL && fDirect->PresentedDirectly();
	if (View() != NULL && View()->Window() != NULL) {
		auto viewLocked = AppKitPtrs::LockedPtr(View());
		if (fSubsurface != NULL) {
			viewLocked->MoveTo(fSubsurface->GetState().x, fSubsurface->GetState().y);
		}
		BSize size = Size();
		viewLocked->ResizeTo(size.width, size.height);
		if (presentedDirectly)
			fDirty.MakeEmpty();
		else
			Invalidate();
	}
	if (fHook.IsSet()) {
		fHook->HandleCommit();
	}
	if (fDirect != NULL)
		_UpdateDirectPresent();
	if (!fState.frameCallbacks.IsEmpty() && FrameClock::Enabled())
		FrameClock::Request(this);
}

void HaikuSurface::SetDirectPresent(HaikuDirectPresent *direct)
{
	if (fDirect != NULL && fDirect != direct)
		fDirect->SurfaceGone();
	fDirect = direct;
}


/*	After a commit of the root surface of a direct window: where its view is
	in the window, and whether a client's frames can go into the screen as
	they are (opaque, one to one, nothing on top of them). */
void HaikuSurface::_UpdateDirectPresent()
{
	BBitmap *bitmap = Bitmap();
	if (fView == NULL || fView->Window() == NULL || bitmap == NULL) {
		fDirect->SurfaceGone();
		return;
	}
	const bool eligible = bitmap->ColorSpace() == B_RGB32
		&& BufferScale() == 1
		&& fState.transform == WlOutput::transformNormal
		&& !fState.viewportSrc.IsValid() && !fState.viewportDst.IsValid()
		&& fSurfaceList.IsEmpty();
	BRect frame;
	{
		auto viewLocked = AppKitPtrs::LockedPtr(fView);
		frame = viewLocked->Bounds();
		for (BView *view = fView; view != NULL; view = view->Parent())
			view->ConvertToParent(&frame);
	}
	fDirect->SurfaceCommitted(frame, eligible,
		(uint32)bitmap->Bounds().IntegerWidth() + 1,
		(uint32)bitmap->Bounds().IntegerHeight() + 1);
}


void HaikuSurface::HandleSetBufferTransform(int32_t transform)
{
	fPendingState.transform = transform;
	fPendingFields |= (1 << fieldTransform);
}

void HaikuSurface::HandleSetBufferScale(int32_t scale)
{
	fPendingState.scale = scale;
	fPendingFields |= (1 << fieldScale);
}

void HaikuSurface::HandleDamageBuffer(int32_t x, int32_t y, int32_t width, int32_t height)
{
	width = std::min(width, 1 << 24);
	height = std::min(height, 1 << 24);
	// in buffer pixels: to surface coordinates, rounded outwards (the scale
	// is the pending one if it changes in this commit)
	const int32_t scale = fPendingFields & (1 << fieldScale) ? std::max(fPendingState.scale, 1) : BufferScale();
	fDirty.Include(BRect(x / scale, y / scale, (x + width + scale - 1) / scale - 1, (y + height + scale - 1) / scale - 1));
}

void HaikuSurface::HandleOffset(int32_t x, int32_t y)
{
	fPendingState.dx = x;
	fPendingState.dy = y;
	fPendingFields |= (1 << fieldOffset);
}
