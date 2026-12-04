#include "HaikuShm.h"

#include <stdio.h>
#include <inttypes.h>
#include <unistd.h>
#include <string.h>

#include <OS.h>
#include <syscalls.h>
#include <vm_defs.h>

extern const struct wl_interface wl_shm_interface;
extern "C" const struct wl_interface haiku_shm_area_v1_interface;


enum {
	SHM_VERSION = 1,
};


HaikuShmGlobal *HaikuShmGlobal::Create(struct wl_display *display)
{
	ObjectDeleter<HaikuShmGlobal> global(new(std::nothrow) HaikuShmGlobal());
	if (!global.IsSet()) return NULL;
	if (!global->Init(display, &wl_shm_interface, SHM_VERSION)) return NULL;
	return global.Detach();
}

void HaikuShmGlobal::Bind(struct wl_client *wl_client, uint32_t version, uint32_t id)
{
	HaikuShm *res = new(std::nothrow) HaikuShm();
	if (res == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	if (!res->Init(wl_client, version, id)) {
		return;
	}
	res->SendFormat(WlShm::formatArgb8888);
	res->SendFormat(WlShm::formatXrgb8888);
}


void HaikuShm::HandleCreatePool(uint32_t id, int32_t fd, int32_t size)
{
	FileDescriptorCloser fdCloser(fd);
	HaikuShmPool *pool = new(std::nothrow) HaikuShmPool();
	if (pool == NULL) {
		wl_client_post_no_memory(Client());
		return;
	}
	if (!pool->Init(Client(), Version(), id)) {
		return;
	}

	pool->fFd.SetTo(fdCloser.Detach());
	pool->Remap(size);
}


HaikuAreaShmGlobal *HaikuAreaShmGlobal::Create(struct wl_display *display)
{
	ObjectDeleter<HaikuAreaShmGlobal> global(new(std::nothrow) HaikuAreaShmGlobal());
	if (!global.IsSet()) return NULL;
	if (!global->Init(display, &haiku_shm_area_v1_interface, 1)) return NULL;
	return global.Detach();
}

void HaikuAreaShmGlobal::Bind(struct wl_client *wl_client, uint32_t version, uint32_t id)
{
	HaikuAreaShm *res = new(std::nothrow) HaikuAreaShm();
	if (res == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	if (!res->Init(wl_client, version, id)) {
		return;
	}
}


void HaikuAreaShm::HandleCreatePool(uint32_t id, int32_t area, uint32_t offset, int32_t size)
{
	HaikuShmPool *pool = new(std::nothrow) HaikuShmPool();
	if (pool == NULL) {
		wl_client_post_no_memory(Client());
		return;
	}
	if (!pool->Init(Client(), Version(), id)) {
		return;
	}
	pool->CloneArea(area, offset, size);
}


/*	The server's own clone of the client's area: the client may delete its
	area, and app_server clones this one for the buffers' bitmaps
	(B_CLONEABLE_AREA). Both are the client's team: an area of another team
	is refused. */
void HaikuShmPool::CloneArea(area_id area, size_t offset, int32_t size)
{
	area_info info;
	if (size <= 0 || get_area_info(area, &info) != B_OK || info.team != getpid()
		|| offset > info.size || (size_t)size > info.size - offset) {
		wl_resource_post_error(ToResource(), HaikuShmAreaV1::errorInvalidArea, "area %" B_PRId32 " cannot hold %" PRId32 " bytes at %zu", area, size, offset);
		return;
	}
	AreaDeleter clone(clone_area("wl_shm area", &fAddress, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA, area));
	if (!clone.IsSet()) {
		wl_resource_post_error(ToResource(), HaikuShmAreaV1::errorInvalidArea, "failed to clone area %" B_PRId32 ": %s", area, strerror(clone.Get()));
		return;
	}
	fAreaRef.SetTo(new(std::nothrow) HaikuShmAreaRef(clone.Get()), true);
	if (!fAreaRef.IsSet()) {
		wl_client_post_no_memory(Client());
		return;
	}
	clone.Detach();
	fClientArea = true;
	fAreaOffset = offset;
	fSize = size;
}


void HaikuShmPool::HandleCreateBuffer(uint32_t id, int32_t offset, int32_t width, int32_t height, int32_t stride, uint32_t format)
{
	HaikuShmBuffer *buffer = new(std::nothrow) HaikuShmBuffer();
	if (buffer == NULL) {
		wl_client_post_no_memory(Client());
		return;
	}
	if (!buffer->Init(Client(), Version(), id)) {
		return;
	}

	color_space colorSpace;
	switch (format) {
	case WlShm::formatArgb8888:
		colorSpace = B_RGBA32;
		break;
	case WlShm::formatXrgb8888:
		colorSpace = B_RGB32;
		break;
	default:
		wl_resource_post_error(ToResource(), HaikuShm::errorInvalidFormat, "unsupported format: %" PRIu32, format);
		return;
	}
	// A pool whose memory could not be mapped has already said so
	// (HandleResize/Remap posted the error); its buffers have nothing in
	// them.
	if (!fAreaRef.IsSet()) {
		wl_resource_post_error(ToResource(), HaikuShm::errorInvalidFd, "buffer of a pool that is not mapped");
		return;
	}
	if (fClientArea && (offset < 0 || height <= 0 || stride <= 0
			|| (size_t)offset + (size_t)stride * height > fSize)) {
		wl_resource_post_error(ToResource(), HaikuShm::errorInvalidStride, "buffer outside of its pool");
		return;
	}
	buffer->fAreaRef = fAreaRef;
	buffer->fBitmap.emplace(fAreaRef->Area(), fAreaOffset + offset, BRect(0, 0, width - 1, height - 1), 0, colorSpace, stride);
	if (buffer->fBitmap.value().InitCheck() < B_OK) {
		wl_resource_post_error(ToResource(), HaikuShm::errorInvalidFormat, "failed to create BBitmap: %s", strerror(buffer->fBitmap.value().InitCheck()));
		return;
	}
}

void HaikuShmPool::Remap(int32_t size)
{
#if 0
	fAddress = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fFd.Get(), 0);
	if (fAddress == MAP_FAILED) {
		fArea.SetTo(errno);
	} else {
		fArea.SetTo(area_for(fAddress));
		set_area_protection(fArea.Get(), B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	}
#endif
	AreaDeleter area(_kern_map_file(
		"wl_shm",
		&fAddress,
		B_ANY_ADDRESS,
		size,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA,
		REGION_NO_PRIVATE_MAP,
		true,
		fFd.Get(),
		0
	));
	if (!area.IsSet()) {
		wl_resource_post_error(ToResource(), HaikuShm::errorInvalidFd, "failed mmap fd %d: %s", fFd.Get(), strerror(area.Get()));
		return;
	}
	fAreaRef.SetTo(new(std::nothrow) HaikuShmAreaRef(area.Get()), true);
	if (!fAreaRef.IsSet()) {
		wl_client_post_no_memory(Client());
		return;
	}
	area.Detach();
	fSize = size;
}

void HaikuShmPool::HandleResize(int32_t size)
{
	if (fClientArea) {
		// a pool over an area is as large as it was made
		if ((size_t)size != fSize)
			wl_resource_post_error(ToResource(), HaikuShm::errorInvalidFd, "a pool over an area cannot be resized");
		return;
	}
	Remap(size);
}
