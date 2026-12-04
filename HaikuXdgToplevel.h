#pragma once
#include "XdgShell.h"
#include <Rect.h>
#include "WaylandServer.h"


struct HaikuXdgSurface;
class HaikuXdgToplevel;
class HaikuDirectPresent;
class BWindow;

// What a toplevel's window (HaikuXdgToplevel.cpp) is to the server.
class WaylandWindow: public WaylandServerWindowMark {
public:
	HaikuXdgToplevel *fToplevel{};

	virtual BWindow *Window() = 0;
	virtual HaikuDirectPresent *DirectPresent() {return NULL;}
	HaikuXdgToplevel *Toplevel() {return fToplevel;}
};

class HaikuXdgToplevel: public XdgToplevel {
private:
	friend class HaikuSurface;
	friend class HaikuXdgSurface;
	friend class WaylandWindow;
	template<class Base> friend class WaylandWindowT;
	friend class XdgSurfaceHook;

	HaikuXdgSurface *fXdgSurface{};
	WaylandWindow *fWindow{};

	bool fSizeLimitsDirty = false;
	int32_t fMinWidth = 0, fMinHeight = 0;
	int32_t fMaxWidth = 0, fMaxHeight = 0;
	int32_t fWidth = 0;
	int32_t fHeight = 0;
	BRect fSavedPos;
	union {
		struct {
			uint32_t maximized: 1;
			uint32_t fullscreen: 1;
			uint32_t activated: 1;
		};
		uint32_t val;
	} fState {};

	uint32_t fResizeSerial = 0;
	bool fSizeChanged = false;

public:
	virtual ~HaikuXdgToplevel();
	static HaikuXdgToplevel *Create(HaikuXdgSurface *xdg_surface, uint32_t id);
	static HaikuXdgToplevel *FromResource(struct wl_resource *resource) {return (HaikuXdgToplevel*)WlResource::FromResource(resource);}

	HaikuXdgSurface *XdgSurface() {return fXdgSurface;}
	BWindow *Window() {return fWindow != NULL ? fWindow->Window() : NULL;}
	void MinSize(int32_t &width, int32_t &height) {width = fMinWidth; height = fMinHeight;}
	void MaxSize(int32_t &width, int32_t &height) {width = fMaxWidth; height = fMaxHeight;}
	void DoSendConfigure();

	void HandleSetParent(struct wl_resource *parent) override;
	void HandleSetTitle(const char *title) override;
	void HandleSetAppId(const char *app_id) override;
	void HandleShowWindowMenu(struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y) override;
	void HandleMove(struct wl_resource *seat, uint32_t serial) override;
	void HandleResize(struct wl_resource *seat, uint32_t serial, uint32_t edges) override;
	void HandleSetMaxSize(int32_t width, int32_t height) override;
	void HandleSetMinSize(int32_t width, int32_t height) override;
	void HandleSetMaximized() override;
	void HandleUnsetMaximized() override;
	void HandleSetFullscreen(struct wl_resource *output) override;
	void HandleUnsetFullscreen() override;
	void HandleSetMinimized() override;
};
