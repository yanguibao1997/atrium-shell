// Reads the backdrop the capture helper publishes in shared memory.
//
// The helper rebuilds the pixels behind the dock from the window stack with the
// dock's own window excluded (see capture_helper.cpp), so what arrives here is
// the real desktop the glass should refract — no masking needed on this side.
#pragma once

#include <cstdint>
#include <vector>

namespace atrium {

// The captured region covers the dock window plus a margin on every side: the
// glass displaces its samples by up to Refract px and the blur taps reach
// further still, so sampling past the window edge must still land on real
// pixels (Atrium's GlassRenderer::kPad).
constexpr int kBackdropPad = 64;

struct BackdropFrame {
    const uint8_t* rgba = nullptr;  // the helper's pixels, or nullptr when none
    const volatile int* liveSeq = nullptr; // the helper's sequence counter, read every frame
    int width = 0, height = 0;
    int x = 0, y = 0; // region top-left in root coordinates
    int scale = 1;    // root px per backdrop px (2 = the helper publishes half-res)
    int seq = 0;      // value of *liveSeq at the last read

    // Current sequence number, read from shared memory.
    int Seq() const { return liveSeq ? *liveSeq : 0; }

    // Copies the frame into `out` (width*height*4, RGBA). Safe to call every
    // frame.
    void Copy(std::vector<uint8_t>* out) const;

    // Drops the mapping. A restarted helper shm_unlinks and recreates the
    // segment, so the old mapping would keep serving its frozen last frame
    // forever; Detach lets a later AttachBackdrop reopen the segment by name.
    void Detach();
};

// Opens the helper's shared segment. Returns false when the helper is not
// running yet. The Launchpad's helper publishes under its own name, so the
// segment to attach to is nameable.
bool AttachBackdrop(BackdropFrame* frame, const char* name = "/atrium-shell-backdrop");

} // namespace atrium
