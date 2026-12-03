/*
 * xemu for Game Vault: the menus in the language the player chose in Game Vault (gv-lang.cc)
 * Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
 */
#pragma once
#include <string>

// the translation of an English menu line, or the line itself
const char *GvT(const char *english);
std::string GvT(const std::string &english);
