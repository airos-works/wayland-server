#pragma once

#include <Handler.h>
#include <Messenger.h>


class ServerHandler: public BHandler {
public:
	enum {
		closureSendMsg = 1,
	};

	ServerHandler();
	virtual ~ServerHandler() = default;

	void MessageReceived(BMessage *msg) final;
};


extern ServerHandler gServerHandler;
extern BMessenger gServerMessenger;


class BWindow;

// A mark on the server's own windows (toplevels and popups).
class WaylandServerWindowMark {
public:
	virtual ~WaylandServerWindowMark() = default;
};

// Whether the program is exiting (the server's loopers are held still).
bool WaylandServerExiting();
// A server window's thread is quitting (its QuitRequested() said yes).
void WaylandWindowQuitting();
// Whether a window is one of the server's (toplevel or popup).
bool IsServerWindow(BWindow *window);

struct wl_client;
// The client whose libwayland-client display is display, or NULL.
struct wl_client *WaylandClientForDisplay(void *display);
