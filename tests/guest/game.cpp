// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// A game executable's main, as biwa build will write it: the runtime does the rest.

#include "biwa/rt/game.h"

int main(int argc, char** argv) {
    static const BiwaGame kGame = BIWA_GAME;
    return biwa_run_game(argc, argv, &kGame);
}
