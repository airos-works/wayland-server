#include "WaylandServer.h"
#include "Wayland.h"
#include "HaikuShm.h"
#include "HaikuCompositor.h"
#include "HaikuSubcompositor.h"
#include "HaikuViewporter.h"
#include "HaikuXdgShell.h"
#include "HaikuXdgSurface.h"
#include "HaikuXdgToplevel.h"
#include "HaikuOutput.h"
#include "HaikuDataDeviceManager.h"
#include "HaikuSeat.h"
#include "HaikuTextInput.h"
#include "HaikuServerDecoration.h"
#include "WaylandEnv.h"

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xdg-shell-protocol.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <map>
#include <vector>
#include <new>

#include <Application.h>
#include <Window.h>
#include <String.h>
#include <File.h>
#include <OS.h>
#include <AppFileInfo.h>
#include <kernel/image.h>

#include "AppKitPtrs.h"


static void Assert(bool cond) {if (!cond) abort();}

extern "C" void
wl_client_dispatch(struct wl_client *client, struct wl_closure *closure);

typedef int (*client_enqueue_proc)(void *client_display, struct wl_closure *closure);


static struct wl_display *sDisplay;

ServerHandler gServerHandler;
BMessenger gServerMessenger;
BLooper *gWaylandLooper;


ServerHandler::ServerHandler(): BHandler("server")
{}

void ServerHandler::MessageReceived(BMessage *msg)
{
	switch (msg->what) {
	case closureSendMsg: {
		struct wl_client *client;
		msg->FindPointer("client", (void**)&client);
		struct wl_closure *closure;
		msg->FindPointer("closure", (void**)&closure);
		wl_client_dispatch(client, closure);
		return;
	}
	default:
		break;
	}
	BHandler::MessageReceived(msg);
}


class Application: public BApplication {
private:
	// TODO: support multiple clients
	struct wl_client *fClient{};

public:
	Application(const char *signature);
	virtual ~Application() = default;

	void AddClient(struct wl_client *client);

	thread_id Run() override;
	void MessageReceived(BMessage *msg) override;
};

Application::Application(const char *signature): BApplication(signature)
{
}

void Application::AddClient(struct wl_client *client)
{
	fClient = client;
}

thread_id Application::Run()
{
	return BLooper::Run();
}

void Application::MessageReceived(BMessage *msg)
{
	switch (msg->what) {
	case B_KEY_MAP_LOADED:
		if (fClient == NULL) return;
		WaylandEnv env(this);
		HaikuSeatGlobal *seat = HaikuGetSeat(fClient);
		if (seat == NULL) return;
		seat->UpdateKeymap();
		return;
	}
	return BApplication::MessageReceived(msg);
}


//#pragma mark - exit

/*	The server's loopers (the "wayland" looper, the windows, the application
	looper when the server made it) live as long as the team: nothing quits
	them, as a program that uses Wayland has no BApplication of its own to
	end. When the program calls exit(), its main thread runs the destructors
	of the libraries, libbe's among them (its list of loopers, its tokens,
	its message ports), while those loopers go on taking messages: a looper
	that wakes up then cannot lock itself and dispatches unlocked
	("looper must be locked before proceeding", airos-works/haiku#291: 1 in
	43 vkcube exits on the M1).

	The first connection registers FreezeAtExit() with atexit(); it runs
	before the destructors of the libraries loaded before it (libbe, this
	one) and holds the server and its windows locked from then on, so that
	none of their threads dispatches anything again: each waits for its lock
	until the team is gone. Locks are taken with time limits (the order is
	the one the server takes them in: the server, then a window), so a
	thread that does not let go only leaves things as they were. */

static bool sOwnApplication = false;
static bool sExiting = false;
static bool sFrozen = false;


bool WaylandServerExiting()
{
	return sExiting;
}


// The threads of the server's windows that are quitting: a window takes a
// while to go (a direct window waits for app_server to end its connection),
// and it has to be gone before libbe's statics are.
static pthread_mutex_t sQuittingLock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<thread_id> sQuittingThreads;


void WaylandWindowQuitting()
{
	pthread_mutex_lock(&sQuittingLock);
	// those gone already are of no interest (thread IDs are not reused)
	for (size_t i = 0; i < sQuittingThreads.size();) {
		thread_info info;
		if (get_thread_info(sQuittingThreads[i], &info) != B_OK)
			sQuittingThreads.erase(sQuittingThreads.begin() + i);
		else
			i++;
	}
	sQuittingThreads.push_back(find_thread(NULL));
	pthread_mutex_unlock(&sQuittingLock);
}


bool IsServerWindow(BWindow *window)
{
	return dynamic_cast<WaylandServerWindowMark*>(window) != NULL;
}


static void FreezeAtExit()
{
	sExiting = true;
	if (gWaylandLooper == NULL)
		return;

	// no request of a client is dispatched any more
	if (gWaylandLooper->LockWithTimeout(1000000) != B_OK) {
		fprintf(stderr, "wayland-server: at exit: the server stays unlocked\n");
		return;
	}
	sFrozen = true;

	// No window starts quitting from now on (QuitRequested() needs the
	// server); those that did are waited for, three seconds each at most.
	pthread_mutex_lock(&sQuittingLock);
	std::vector<thread_id> quitting;
	quitting.swap(sQuittingThreads);
	pthread_mutex_unlock(&sQuittingLock);
	for (thread_id thread: quitting) {
		if (thread == find_thread(NULL))
			continue;
		status_t result;
		wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, 3000000, &result);
	}

	// the windows of the server: their threads stop at their next message
	if (be_app != NULL) {
		BWindow *windows[64];
		int32 count = 0;
		for (int32 i = 0; count < 64; i++) {
			BWindow *window = be_app->WindowAt(i);
			if (window == NULL)
				break;
			windows[count++] = window;
		}
		for (int32 i = 0; i < count; i++) {
			// Lock() checks that the window still exists first. A window
			// that is quitting (its toplevel was destroyed just before the
			// exit: a direct window waits for app_server to stop its
			// connection first) holds its lock until it is gone; it has to
			// be gone before libbe's statics are, or its last messages are
			// deleted into a destroyed cache (vkcube, M1). Three seconds at
			// most for a window that does not let go.
			const bigtime_t until = system_time() + 3000000;
			status_t status;
			while ((status = windows[i]->LockWithTimeout(50000)) == B_TIMED_OUT
				&& system_time() < until) {
			}
			if (status != B_OK)
				continue;
			if (!IsServerWindow(windows[i]))
				windows[i]->Unlock();
		}
	}

	// the application looper, when it is the server's
	if (sOwnApplication && be_app != NULL)
		be_app->LockWithTimeout(500000);
}


//#pragma mark - entry points

_EXPORT uint32 wl_ips_version = 2;

// A client's events go to its display (libwayland-client) through
// ips_enqueue(): once the client has disconnected (wl_ips_client_disconnected,
// from wl_display_disconnect() before it frees the display), they are dropped.
// Requests it sent before are still dispatched by the "wayland" looper after
// that, and the events they make would otherwise land in freed memory (vkcube
// crashed at its exit in display_enqueue()).
struct IpsClient {
	void *display;
	client_enqueue_proc enqueue;
	struct wl_client *client;
	bool connected;
};

static pthread_mutex_t sClientsLock = PTHREAD_MUTEX_INITIALIZER;
static std::map<struct wl_client*, IpsClient*> sClients;


static int ips_enqueue(void *data, struct wl_closure *closure)
{
	IpsClient *ipsClient = (IpsClient*)data;
	pthread_mutex_lock(&sClientsLock);
	int result = 0;
	if (ipsClient->connected)
		result = ipsClient->enqueue(ipsClient->display, closure);
		// else the closure is leaked: it is libwayland's, and few
	pthread_mutex_unlock(&sClientsLock);
	return result;
}


extern "C" _EXPORT int wl_ips_client_connected(void **clientOut, void *clientDisplay, client_enqueue_proc display_enqueue)
{
	// libwayland-client dlclose()s this library in wl_display_disconnect(),
	// but what it made stays in the team: the application, the "wayland"
	// looper and their handlers, whose code and vtables would then be
	// unmapped. The next message to them, or anything that looks at the
	// team's loopers (the accessibility bridge's dynamic_cast), crashed the
	// team (vulkaninfo, which connects and disconnects at once). One more
	// reference of our own keeps the library loaded for the team's life.
	static void *sSelf = dlopen("wayland-server-inproc.so", 0);
	(void)sSelf;

	if (gServerHandler.Looper() == NULL) {
		gWaylandLooper = new BLooper("wayland", B_DISPLAY_PRIORITY);
		gWaylandLooper->AddHandler(&gServerHandler);
		gServerMessenger.SetTo(&gServerHandler);
		gWaylandLooper->Run();
	}

	if (be_app == NULL) {
		BString signature = "application/x-vnd.Wayland-App";
		int32 cookie = 0;
		image_info info;
		while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
			if (info.type != B_APP_IMAGE)
				continue;
			BFile appFile(info.name, B_READ_ONLY);
			if (appFile.InitCheck() == B_OK) {
				BAppFileInfo info(&appFile);
				if (info.InitCheck() == B_OK) {
					char file_signature[B_MIME_TYPE_LENGTH];
					if (info.GetSignature(file_signature) == B_OK)
						signature.SetTo(file_signature);
				}
			}
			break;
		}
		new Application(signature.String());
		be_app->Run();
		sOwnApplication = true;
	}

	static bool sFreezeRegistered = false;
	if (!sFreezeRegistered) {
		sFreezeRegistered = true;
		atexit(FreezeAtExit);
	}

	fprintf(stderr, "wl_ips_client_connected\n");
	if (sDisplay == NULL) {
		sDisplay = wl_display_create();

		HaikuSeatGlobal *seat {};

		Assert(HaikuShmGlobal::Create(sDisplay) != NULL);
		Assert(HaikuAreaShmGlobal::Create(sDisplay) != NULL);
		Assert(HaikuCompositorGlobal::Create(sDisplay) != NULL);
		Assert(HaikuSubcompositorGlobal::Create(sDisplay) != NULL);
		Assert(HaikuViewporterGlobal::Create(sDisplay) != NULL);
		Assert(HaikuOutputGlobal::Create(sDisplay) != NULL);
		Assert(HaikuDataDeviceManagerGlobal::Create(sDisplay) != NULL);
		Assert((seat = HaikuSeatGlobal::Create(sDisplay)) != NULL);
		Assert(HaikuTextInputGlobal::Create(sDisplay, seat) != NULL);
		Assert(HaikuXdgShell::Create(sDisplay) != NULL);
		Assert(HaikuServerDecorationManagerGlobal::Create(sDisplay) != NULL);
	}
	fprintf(stderr, "display: %p\n", sDisplay);
	IpsClient *ipsClient = new(std::nothrow) IpsClient{clientDisplay, display_enqueue, NULL, true};
	if (ipsClient == NULL)
		return -1;
	struct wl_client *client = wl_client_create_ips(sDisplay, ipsClient, ips_enqueue);
	fprintf(stderr, "client: %p\n", client);
	if (client == NULL) {
		delete ipsClient;
		return -1;
	}
	ipsClient->client = client;
	pthread_mutex_lock(&sClientsLock);
	sClients[client] = ipsClient;
	pthread_mutex_unlock(&sClientsLock);
	static_cast<Application*>(be_app)->AddClient(client);

	*clientOut = client;

	return 0;
/*
	wl_client_destroy(client);
	wl_display_destroy(display);
*/
}

// The client whose libwayland-client display is display (the server
// locked), for haiku_wl_direct_api(): NULL once it disconnected.
struct wl_client *WaylandClientForDisplay(void *display)
{
	pthread_mutex_lock(&sClientsLock);
	struct wl_client *client = NULL;
	for (auto &entry: sClients) {
		if (entry.second->display == display && entry.second->connected) {
			client = entry.first;
			break;
		}
	}
	pthread_mutex_unlock(&sClientsLock);
	return client;
}


extern "C" _EXPORT void wl_ips_client_disconnected(void *client)
{
	// Called by libwayland-client's wl_display_disconnect() (air/OS) before it
	// frees the display: nothing goes to it from now on. The wl_client stays
	// (wl_client_destroy() does not know in-process clients): its windows
	// are its requests' to close, and the team usually ends.
	pthread_mutex_lock(&sClientsLock);
	auto it = sClients.find((struct wl_client*)client);
	if (it != sClients.end()) {
		it->second->connected = false;
		sClients.erase(it);
	}
	pthread_mutex_unlock(&sClientsLock);
}


extern "C" _EXPORT int wl_ips_closure_send(void *clientIn, struct wl_closure *closure)
{
	struct wl_client *client = (struct wl_client*)clientIn;

	// While the program exits the server stands still (FreezeAtExit()): a
	// request sent then (a destructor's roundtrip) would never be answered,
	// and its sender would wait forever. It fails instead, as with a
	// compositor that went away: libwayland-client marks the display broken
	// and the wait returns.
	if (sFrozen) {
		errno = EPIPE;
		return -1;
	}

	if (true) {
		BMessage msg(ServerHandler::closureSendMsg);
		msg.AddPointer("client", client);
		msg.AddPointer("closure", closure);
		gServerMessenger.SendMessage(&msg);
	} else {
		wl_client_dispatch(client, closure);
	}

	return 0;
}
