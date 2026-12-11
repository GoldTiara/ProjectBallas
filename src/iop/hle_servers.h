// SPDX-License-Identifier: GPL-3.0-or-later
//
// High-level replacements for the IOP modules the game talks to over SIF RPC:
// CDVDFSV (disc access), LOADFILE (module loading), the IOP heap and MCSERV
// (memory cards). They run
// on the host and read the user's disc image directly.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>

#include "ee/sif.h"
#include "iso/iso9660.h"

namespace ballas::audio {
class Mixer;
}

namespace ballas::iop {

// clock returns the guest time in milliseconds (used for audio stream
// positions); it may be empty.
// Fixes the date and time the CD clock reports (0: the host's), for
// deterministic runs.
void set_fixed_clock(long long unix_time);

// `mixer` receives the game's sound effects; it may be null (no output).
// `memcard_dir` is the folder of the memory card in slot 1 (empty: no card).
void install_hle_servers(ee::Sif& sif, const iso::Image& disc, std::function<uint64_t()> clock = {},
                         audio::Mixer* mixer = nullptr, const std::filesystem::path& memcard_dir = {});

}  // namespace ballas::iop
