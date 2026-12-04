// SPDX-License-Identifier: GPL-3.0-or-later
//
// High-level replacements for the IOP modules the game talks to over SIF RPC:
// CDVDFSV (disc access), LOADFILE (module loading) and the IOP heap. They run
// on the host and read the user's disc image directly.
#pragma once
#include "ee/sif.h"
#include "iso/iso9660.h"

namespace ballas::iop {

void install_hle_servers(ee::Sif& sif, const iso::Image& disc);

}  // namespace ballas::iop
