// Native sound driver: replaces Konami's IOP sound driver (sddrv_mn.irx in
// MODNCD.IPK) instead of emulating the IOP and the SPU2. The EE's command ring
// (jsifman.cpp) feeds it: bank loads read the stage's sound section straight from
// the disc, sound effects are the banks' MIDI sequences played by our own sampler
// (PS-ADPCM voices with SPU-style ADSR envelopes, mixed in stereo float), output
// through WASAPI on an audio thread. See docs/NOTES.md "Sound".
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct Iso;
struct SoundDriver;

// live: open the default audio device (the window). wav_path (MGO_SND_WAV): render
// into a WAV file instead, advanced by snd_vblank (deterministic; headless tests).
SoundDriver* snd_create(bool live, const std::string& wav_path, std::string& info);
void snd_free(SoundDriver* s);

// Command 0x4C: the IPSQ bank(s) at absolute disc sector `lba` (`slot` = the command's c,
// a request tag kept for savestates; each bank replaces the loaded one of its own type).
// False if no bank is there.
bool snd_load_bank(SoundDriver* s, Iso& iso, uint32_t lba, uint32_t slot);
// Absolute sector of a STAGE_N.DAT stage's sound section (0 if none), e.g. "ntmenu2".
uint32_t snd_find_stage_bank(Iso& iso, const std::string& stage);
// Any other ring command: 0x43 play (cmd bits 0-11 = effect ID, 12-23 = key; a = pan /
// distance; c = serial), 0x44 stop, 0x46 pitch, others update running effects.
void snd_command(SoundDriver* s, uint32_t cmd, uint32_t a, uint32_t b, uint32_t c);
void snd_vblank(SoundDriver* s);   // WAV mode: render 1/60 s
void snd_stop_all(SoundDriver* s); // (state load)

// The bank loads that make up the current state, {sector, c}, oldest first (savestates keep them).
std::vector<std::pair<uint32_t, uint32_t>> snd_banks(const SoundDriver* s);
std::string snd_report(const SoundDriver* s);
