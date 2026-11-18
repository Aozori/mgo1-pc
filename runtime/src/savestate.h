// Savestates (savestate.cpp): save / restore the whole emulated machine.
#pragma once
#include <string>

struct Emu;

bool save_state(Emu& e, const std::string& path);
bool load_state(Emu& e, const std::string& path, std::string& error);
