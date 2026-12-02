#include "backdrop.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

namespace atrium {

namespace {

constexpr const char* kShmName = "/atrium-shell-backdrop";

struct ShmHeader {
    volatile int seq;
    volatile int width;
    volatile int height;
    volatile int x;
    volatile int y;
    int pad[2];
};

} // namespace

void BackdropFrame::Copy(std::vector<uint8_t>* out) const
{
    if (!rgba || width <= 0 || height <= 0)
        return;
    out->resize(size_t(width) * height * 4);
    memcpy(out->data(), rgba, out->size());
}

void BackdropFrame::Detach()
{
    if (!rgba)
        return;
    // The mapping is the header plus the pixel block; `rgba` points one
    // header in. The size formula matches AttachBackdrop's fstat exactly.
    const int w = width > 0 ? width : 1, h = height > 0 ? height : 1;
    munmap((void*)(rgba - sizeof(ShmHeader)), sizeof(ShmHeader) + size_t(w) * h * 4);
    rgba = nullptr;
    liveSeq = nullptr;
    seq = 0;
    width = height = 0;
    x = y = 0;
    scale = 1;
}

bool AttachBackdrop(BackdropFrame* frame, const char* name)
{
    const int fd = shm_open(name, O_RDONLY, 0);
    if (fd < 0)
        return false;

    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < off_t(sizeof(ShmHeader)))
    {
        close(fd);
        return false;
    }

    void* p = mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return false;

    auto* hdr = (ShmHeader*)p;
    frame->width = hdr->width;
    frame->height = hdr->height;
    frame->x = hdr->x;
    frame->y = hdr->y;
    frame->scale = hdr->pad[0] > 0 ? hdr->pad[0] : 1;
    // Keep a pointer to the live counter: copying the value once would make
    // every frame look like the same frame and the texture would never update.
    frame->liveSeq = &hdr->seq;
    frame->seq = hdr->seq;
    frame->rgba = (const uint8_t*)(hdr + 1);
    printf("[backdrop] attached %dx%d at (%d,%d)\n", frame->width, frame->height, frame->x,
           frame->y);
    return true;
}

} // namespace atrium
