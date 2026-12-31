// The launcher, the F9 settings and the save list, drawn in the style of the game's own menus.
#pragma once

#include "psp.h"

namespace circuit::ui {

struct Slot { std::string title, detail; std::filesystem::path icon; bool used = false; };

// All of these take over the window until the player is done.
bool run_launcher();   // false to quit, otherwise g_opt.disc is a disc that checks out
void run_settings();
enum class Pick { Load, Save, Delete };
int pick_save(Pick what, const std::vector<Slot> &slots, bool circle_confirms);  // -1 for cancel

}  // namespace circuit::ui
