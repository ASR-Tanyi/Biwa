// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include "biwa/core/error.h"
#include "biwa/nx/pfs0.h"
#include "biwa/nx/storage.h"

namespace biwa::nx {

// The files of a dumped game: its NCAs, the content metas' among them, and tickets. An NSP holds
// those of one title, as a rule; a game card may hold the game, an update and add-on content.
struct GamePackage {
    Pfs0 files;
    bool game_card = false;  // an XCI, not an NSP
};

// Opens an NSP, which is a PFS0 container, or an XCI, a game card's image:
//
//   0x000  RSA signature of the header
//   0x100  "HEAD"
//   0x130  offset (u64) and header size (u64) of the root HFS0
//
// The root HFS0's files are the card's partitions, each an HFS0 too: `secure` holds the game's files
// (`update` holds a system update; `normal` and `logo` what a console shows of a card it cannot
// start). Some dumps put the card's 0x1000-byte key area before the image; it is skipped.
// Errc::kInvalidArgument if the storage is neither, Errc::kCorrupt if it is one but is damaged.
Result<GamePackage> OpenGamePackage(StoragePtr storage);

}  // namespace biwa::nx
