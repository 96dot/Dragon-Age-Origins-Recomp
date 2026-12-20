#pragma once
// Debug aid for one-frame rendering glitches (DAO_FRAME_HISTORY=1): a thread
// records each presented frame that differs from the last one (half resolution)
// into a ring of 180 frames, and flags a frame that differs from both
// neighbours while they match each other - a single-frame flicker - saving the
// three frames to userdata/flicker/.
// SaveFrameHistory (F12) writes the whole ring to userdata/history/<time>_<n>/.

namespace dao::gpu
{
    void StartFrameHistory(const std::filesystem::path& userRoot);
    void SaveFrameHistory();
}
