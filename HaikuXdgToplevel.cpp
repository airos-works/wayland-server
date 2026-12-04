#include "HaikuXdgToplevel.h"
#include "HaikuXdgShell.h"
#include "HaikuXdgSurface.h"
#include "HaikuCompositor.h"
#include "HaikuSeat.h"
#include "HaikuServerDecoration.h"
#include "WaylandEnv.h"
#include "HaikuDirectPresent.h"
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xdg-shell-protocol.h>

#include "AppKitPtrs.h"

#include <Window.h>
#include <DirectWindow.h>
#include <Screen.h>
#include "HaikuOutput.h"

#include <cmath>
#include <algorithm>

static void Assert(bool cond) {if (!cond) abort();}


/*	A toplevel's window: an ordinary BWindow, or where clients may put frames
	into the screen themselves (HaikuDirectPresent::WindowsEnabled()) a
	BDirectWindow, the same otherwise. */
template<class Base>
class WaylandWindowT: public Base, public WaylandWindow {
public:
	WaylandWindowT(HaikuXdgToplevel *toplevel, BRect frame, const char* title, window_look look, window_feel feel, uint32 flags, uint32 workspace = B_CURRENT_WORKSPACE);
	virtual ~WaylandWindowT() = default;

	BWindow *Window() final {return this;}

	bool QuitRequested() final;
	void WindowActivated(bool isActive) final;
	void WorkspacesChanged(uint32 oldWorkspace, uint32 newWorkspace) final;
	void FrameResized(float newWidth, float newHeight) final;
	void ScreenChanged(BRect frame, color_space mode) final;
	void DispatchMessage(BMessage *msg, BHandler *target) final;

private:
	void UpdateRefreshRate();
};


class WaylandDirectWindow: public WaylandWindowT<BDirectWindow> {
public:
	WaylandDirectWindow(HaikuXdgToplevel *toplevel, BRect frame, const char* title, window_look look, window_feel feel, uint32 flags, uint32 workspace = B_CURRENT_WORKSPACE);
	virtual ~WaylandDirectWindow();

	HaikuDirectPresent *DirectPresent() final {return fDirect;}
	void DirectConnected(direct_buffer_info *info) final;

private:
	HaikuDirectPresent *fDirect;
};


template<class Base>
WaylandWindowT<Base>::WaylandWindowT(HaikuXdgToplevel *toplevel, BRect frame, const char* title, window_look look, window_feel feel, uint32 flags, uint32 workspace):
	Base(frame, title, look, feel, flags, workspace)
{
	fToplevel = toplevel;
}

template<class Base>
bool WaylandWindowT<Base>::QuitRequested()
{
	WaylandEnv vlEnv(this);
	if (fToplevel == NULL) {
		WaylandWindowQuitting();
		return true;
	}
	fToplevel->SendClose();
	return false;
}

template<class Base>
void WaylandWindowT<Base>::WindowActivated(bool isActive)
{
	WaylandEnv vlEnv(this);
	if (isActive != fToplevel->fState.activated) {
		fToplevel->fState.activated = !fToplevel->fState.activated;
		fToplevel->DoSendConfigure();
		fToplevel->XdgSurface()->SendConfigure(fToplevel->XdgSurface()->NextSerial());
	}

	if (isActive)
		UpdateRefreshRate();
}

template<class Base>
void WaylandWindowT<Base>::WorkspacesChanged(uint32 oldWorkspace, uint32 newWorkspace)
{
	UpdateRefreshRate();
}

template<class Base>
void WaylandWindowT<Base>::ScreenChanged(BRect frame, color_space mode)
{
	// the resolution or the scale of the desktop changed
	WaylandEnv vlEnv(this);
	HaikuOutputsUpdate();
}

template<class Base>
void WaylandWindowT<Base>::FrameResized(float newWidth, float newHeight)
{
	WaylandEnv vlEnv(this);

	if (fToplevel->fSizeChanged) {
		fToplevel->fSizeChanged = false;
		return;
	}

	if(!fToplevel->XdgSurface()->HasServerDecoration())
		return;

	if ((int32_t)newWidth + 1 == fToplevel->fWidth && (int32_t)newHeight + 1 == fToplevel->fHeight)
		return;

	fToplevel->fWidth = (int32_t)newWidth + 1;
	fToplevel->fHeight = (int32_t)newHeight + 1;

	fToplevel->fResizeSerial = fToplevel->XdgSurface()->NextSerial();

	fToplevel->DoSendConfigure();
	fToplevel->XdgSurface()->SendConfigure(fToplevel->fResizeSerial);
}

template<class Base>
void WaylandWindowT<Base>::DispatchMessage(BMessage *msg, BHandler *target)
{
	switch (msg->what) {
	case B_KEY_UP:
	case B_UNMAPPED_KEY_UP:
	case B_KEY_DOWN:
	case B_UNMAPPED_KEY_DOWN:
		{
			int32 key;
			uint32 modifiers;
			if (msg->FindInt32("key", &key) == B_OK) {
				msg->FindInt32("modifiers", (int32*)&modifiers);
				if (key == 0x0e) { // Print Screen
					Base::DispatchMessage(msg, target);
					return;
				}
				if (modifiers & B_CONTROL_KEY) {
					switch (key) {
						case 0x26: // Command + Tab
							Base::DispatchMessage(msg, target);
							return;
					}
				}
			}
			target->MessageReceived(msg);
			return;
		}
	}
	Base::DispatchMessage(msg, target);
}

template<class Base>
void WaylandWindowT<Base>::UpdateRefreshRate()
{
	float rate = 60.0;

	BScreen scr(B_MAIN_SCREEN_ID);
	display_mode mode;
	if (scr.GetMode(&mode) == B_OK)	{
		float screenrate = rint(10 * float(mode.timing.pixel_clock * 1000)
						/ float(mode.timing.h_total * mode.timing.v_total)) / 10.0;
		if (!std::isnan(screenrate))
			rate = std::clamp(screenrate, 25.0f, 144.0f);
	}

	Base::SetPulseRate(1000000 / rate);
}


// On a desktop drawn at a higher density a direct window is only connected
// when it asks for the frame buffer's own pixels (B_DIRECT_DEVICE_PIXELS);
// frames are enlarged on their way into the screen.
WaylandDirectWindow::WaylandDirectWindow(HaikuXdgToplevel *toplevel, BRect frame, const char* title, window_look look, window_feel feel, uint32 flags, uint32 workspace):
	WaylandWindowT<BDirectWindow>(toplevel, frame, title, look, feel, flags | B_DIRECT_DEVICE_PIXELS, workspace),
	fDirect(new HaikuDirectPresent(this))
{
}

WaylandDirectWindow::~WaylandDirectWindow()
{
	// DirectConnected() is not called on a window half taken down: the
	// connection ends first (B_DIRECT_STOP), then the present goes
	if (!IsHidden())
		Hide();
	Sync();
	delete fDirect;
	fDirect = NULL;
}

void WaylandDirectWindow::DirectConnected(direct_buffer_info *info)
{
	if (fDirect != NULL)
		fDirect->Connected(info);
}


bool IsDirectWaylandWindow(BWindow *window)
{
	return dynamic_cast<WaylandDirectWindow*>(window) != NULL;
}


//#pragma mark - HaikuXdgToplevel

void HaikuXdgToplevel::DoSendConfigure()
{
	uint32_t stateArray[3];
	struct wl_array state {
		.size = 0,
		.alloc = sizeof(stateArray),
		.data = &stateArray[0]
	};
	uint32_t *p = (uint32_t*)state.data;

	if (fState.maximized ) {*p++ = XdgToplevel::stateMaximized;}
	if (fState.fullscreen) {*p++ = XdgToplevel::stateFullscreen;}
	if (fState.activated ) {*p++ = XdgToplevel::stateActivated;}

	state.size = (uint8_t*)p - (uint8_t*)state.data;
	SendConfigure(fWidth, fHeight, &state);
}

void HaikuXdgToplevel::HandleSetParent(struct wl_resource *_parent)
{
	// TODO: update root window when parent window is closed
	HaikuXdgToplevel *parent = HaikuXdgToplevel::FromResource(_parent);
	if (parent == NULL) {
		if (XdgSurface()->fRoot != XdgSurface()) {
			Window()->RemoveFromSubset(XdgSurface()->fRoot->Window());
			Window()->SetFeel(B_NORMAL_WINDOW_FEEL);
			XdgSurface()->fRoot = XdgSurface();
		}
	} else {
		XdgSurface()->fRoot = parent->XdgSurface()->fRoot;
		Window()->SetFeel(B_FLOATING_SUBSET_WINDOW_FEEL);
		Window()->AddToSubset(parent->XdgSurface()->fRoot->Window());
	}
}

void HaikuXdgToplevel::HandleSetTitle(const char *title)
{
	Window()->SetTitle(title);
}

void HaikuXdgToplevel::HandleSetAppId(const char *app_id)
{
}

void HaikuXdgToplevel::HandleShowWindowMenu(struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y)
{
}

void HaikuXdgToplevel::HandleMove(struct wl_resource *_seat, uint32_t serial)
{
	HaikuSeat *seat = HaikuSeat::FromResource(_seat);
	seat->GetGlobal()->DoTrack(HaikuSeatGlobal::trackMove);
}

void HaikuXdgToplevel::HandleResize(struct wl_resource *_seat, uint32_t serial, uint32_t edges)
{
	HaikuSeat *seat = HaikuSeat::FromResource(_seat);
	seat->GetGlobal()->DoTrack(HaikuSeatGlobal::trackResize, {.resizeEdge = (XdgToplevel::ResizeEdge)edges});
}

void HaikuXdgToplevel::HandleSetMaxSize(int32_t width, int32_t height)
{
	fSizeLimitsDirty = true;
	fMaxWidth = width;
	fMaxHeight = height;
}

void HaikuXdgToplevel::HandleSetMinSize(int32_t width, int32_t height)
{
	fSizeLimitsDirty = true;
	fMinWidth = width;
	fMinHeight = height;
}

void HaikuXdgToplevel::HandleSetMaximized()
{
}

void HaikuXdgToplevel::HandleUnsetMaximized()
{
}

void HaikuXdgToplevel::HandleSetFullscreen(struct wl_resource *output)
{
	if (fState.fullscreen) return;
	fState.fullscreen = true;
	fSizeChanged = true;
	fSavedPos = Window()->Frame();
	BRect screenFrame = BScreen(Window()).Frame();
	Window()->MoveTo(screenFrame.LeftTop());
	Window()->ResizeTo(screenFrame.Width(), screenFrame.Height());
	fWidth = (int32_t)screenFrame.Width() + 1;
	fHeight = (int32_t)screenFrame.Height() + 1;
	DoSendConfigure();
	XdgSurface()->SendConfigure(XdgSurface()->NextSerial());
}

void HaikuXdgToplevel::HandleUnsetFullscreen()
{
	if (!fState.fullscreen) return;
	fState.fullscreen = false;
	fSizeChanged = true;
	Window()->MoveTo(fSavedPos.LeftTop());
	Window()->ResizeTo(fSavedPos.Width(), fSavedPos.Height());
	fWidth = (int32_t)fSavedPos.Width() + 1;
	fHeight = (int32_t)fSavedPos.Height() + 1;
	DoSendConfigure();
	XdgSurface()->SendConfigure(XdgSurface()->NextSerial());
}

void HaikuXdgToplevel::HandleSetMinimized()
{
}


HaikuXdgToplevel *HaikuXdgToplevel::Create(HaikuXdgSurface *xdgSurface, uint32_t id)
{
	HaikuXdgToplevel *xdgToplevel = new(std::nothrow) HaikuXdgToplevel();
	if (!xdgToplevel) {
		wl_client_post_no_memory(xdgSurface->Client());
		return NULL;
	}
	if (!xdgToplevel->Init(xdgSurface->Client(), xdgSurface->Version(), id)) {
		return NULL;
	}

	xdgToplevel->fXdgSurface = xdgSurface;
	if (HaikuDirectPresent::WindowsEnabled())
		xdgToplevel->fWindow = new WaylandDirectWindow(xdgToplevel, BRect(), "", B_NO_BORDER_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, 0);
	else
		xdgToplevel->fWindow = new WaylandWindowT<BWindow>(xdgToplevel, BRect(), "", B_NO_BORDER_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, 0);
	xdgSurface->fSurface->AttachWindow(xdgToplevel->fWindow->Window());
	xdgSurface->fSurface->SetDirectPresent(xdgToplevel->fWindow->DirectPresent());

	return xdgToplevel;
}

HaikuXdgToplevel::~HaikuXdgToplevel()
{
	fXdgSurface->Surface()->SetDirectPresent(NULL);
	fXdgSurface->Surface()->Detach();

	if (fWindow != NULL) {
		fWindow->fToplevel = NULL;
		fWindow->Window()->PostMessage(B_QUIT_REQUESTED);
		//fWindow->Lock();
		//fWindow->Quit();
		fWindow = NULL;
	}
}
