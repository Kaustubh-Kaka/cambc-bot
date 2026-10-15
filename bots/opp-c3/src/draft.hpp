#pragma once
// Fixed-deck draft: take the first champion from cfg::deck our team does not have yet.
// Picked first thing in the turn so a fuel overrun can never cause a random pick.
#include <cambc.h>
#include <algorithm>
#include <string_view>
#include "config.hpp"

inline void play_draft() {
    static bool wrote = false;
    if (!wrote) { cambc::draft_memory = std::string_view("main-bot v1"); wrote = true; }
    const auto mine = cambc::draft::current_draft(cambc::team::ally);
    for (auto pick : cfg::deck) {
        if (std::find(mine.begin(), mine.end(), pick) != mine.end()) continue;
        cambc::draft::pick(pick);
        break;
    }
}
