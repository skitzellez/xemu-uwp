/*
 * xemu for Game Vault: the menus in the language the player chose in Game Vault
 * Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
 *
 * Game Vault writes its language (en, pt, es, fr, de, it) to vault\language.txt in the shared folder; xemu reads it
 * once (xemu_gv_language_index, xemu.c). A line not in gv-lang.tsv stays English.
 */
#include "gv-lang.hh"

#include <cstring>

extern "C" int xemu_gv_language_index(void);

namespace {
struct Row {
    const char *t[6];
};
const Row kRows[] = {
#include "gv-lang-table.h"
};
}

const char *GvT(const char *english)
{
    static int lang = -1;
    if (lang < 0) {
        lang = xemu_gv_language_index();
        if (lang < 0 || lang > 5) {
            lang = 0;
        }
    }
    if (!english || lang == 0) {
        return english;
    }
    for (const Row &r : kRows) {
        if (std::strcmp(r.t[0], english) == 0) {
            return r.t[lang];
        }
    }
    return english;
}

std::string GvT(const std::string &english)
{
    return GvT(english.c_str());
}
