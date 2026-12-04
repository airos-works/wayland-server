#pragma once

#include <optional>

#include "WlGlobal.h"
#include "Wayland.h"
#include "HaikuShmAreaV1.h"

#include <Bitmap.h>

#include <Referenceable.h>
#include <AutoDeleter.h>
#include <AutoDeleterOS.h>


class HaikuShmGlobal: public WlGlocal {
public:
	static HaikuShmGlobal *Create(struct wl_display *display);
	virtual ~HaikuShmGlobal() = default;
	void Bind(struct wl_client *wl_client, uint32_t version, uint32_t id) final;
};

class HaikuShm: public WlShm {
public:
	virtual ~HaikuShm() = default;
	void HandleCreatePool(uint32_t id, int32_t fd, int32_t size) final;
};

// haiku_shm_area_v1: pools over areas of the client's team (in-process
// clients share it), drawn from without a copy
class HaikuAreaShmGlobal: public WlGlocal {
public:
	static HaikuAreaShmGlobal *Create(struct wl_display *display);
	virtual ~HaikuAreaShmGlobal() = default;
	void Bind(struct wl_client *wl_client, uint32_t version, uint32_t id) final;
};

class HaikuAreaShm: public HaikuShmAreaV1 {
public:
	virtual ~HaikuAreaShm() = default;
	void HandleDestroy() final {Destroy();}
	void HandleCreatePool(uint32_t id, int32_t area, uint32_t offset, int32_t size) final;
};

class HaikuShmAreaRef: public BReferenceable {
private:
	AreaDeleter fArea;

public:
	HaikuShmAreaRef(area_id area): fArea(area) {}
	area_id Area() const {return fArea.Get();}
};

class HaikuShmPool: public WlShmPool {
private:
	friend class HaikuShm;
	friend class HaikuAreaShm;
	friend class HaikuShmBuffer;

	FileDescriptorCloser fFd;
	BReference<HaikuShmAreaRef> fAreaRef;
	void *fAddress {};
	size_t fSize {};
	// a pool over an area of the client's (haiku_shm_area_v1): where in it
	bool fClientArea {};
	size_t fAreaOffset {};

	void Remap(int32_t size);
	void CloneArea(area_id area, size_t offset, int32_t size);

public:
	virtual ~HaikuShmPool() = default;
	void HandleCreateBuffer(uint32_t id, int32_t offset, int32_t width, int32_t height, int32_t stride, uint32_t format) final;
	void HandleResize(int32_t size) final;
};

class HaikuShmBuffer: public WlBuffer, public BReferenceable {
private:
	friend class HaikuShmPool;

	BReference<HaikuShmAreaRef> fAreaRef;
	std::optional<BBitmap> fBitmap;

public:
	static HaikuShmBuffer *FromResource(struct wl_resource *resource) {return (HaikuShmBuffer*)WlResource::FromResource(resource);}
	virtual ~HaikuShmBuffer() = default;

	void HandleDestroy() final {ReleaseReference();}

	void LastReferenceReleased() final {Destroy();}

	inline BBitmap &Bitmap() {return fBitmap.value();}
};
