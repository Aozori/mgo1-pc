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

// The driver's two VAG stream channels (commands 0xC0-0xDC, channel = bit 0): for 0xCD
// `data` is the 0x40-byte VAG header at EE `a`, for 0xD2 the `b` chunks fed from EE `a`
// (0x800 bytes each, 0x1000 for a stereo stream: snd_stream_stereo).
void snd_stream_command(SoundDriver* s, uint32_t cmd, uint32_t a, uint32_t b, const std::vector<uint8_t>& data);
bool snd_stream_stereo(SoundDriver* s, int ch);
// The channel's six status words, as the driver writes them at status + 0x50 + ch * 0x18
// (state, pitch | chunk size << 19, stereo | played bytes << 1, bytes received, chunks the
// EE may have fed, chunks fed); call once per VBlank.
void snd_stream_status(SoundDriver* s, int ch, uint32_t w[6]);

// The driver's music player (commands 0x80-0xA7: MTAF songs). For 0x92 `data` is the
// 0x800-byte header at EE `a`, for 0x97 the `b` blocks fed from EE `a` (snd_music_block
// bytes each). Status: the eleven words the driver writes at status + 0 (state, blocks the
// EE may have fed, blocks fed, positions, frames played, block size, loop points).
void snd_music_command(SoundDriver* s, uint32_t cmd, uint32_t a, uint32_t b, const std::vector<uint8_t>& data);
uint32_t snd_music_block(SoundDriver* s);
// The running-effects table the driver writes at status + 0x8C: per sequence slot (44)
// {effect ID | key << 13 (0x1FFF: free), serial}. The EE checks it (query 0x47) to see
// which of its effects still play, e.g. to keep updating a moving one.
void snd_effect_status(SoundDriver* s, uint32_t w[88]);
void snd_music_status(SoundDriver* s, uint32_t w[11]);
// The music player's and stream channels' state for savestates (snd_stop_all clears it;
// load it after the banks are restored).
std::vector<uint8_t> snd_save_streams(SoundDriver* s);
bool snd_load_streams(SoundDriver* s, const std::vector<uint8_t>& v);
void snd_stop_all(SoundDriver* s); // (state load)

// The bank loads that make up the current state, {sector, c}, oldest first (savestates keep them).
std::vector<std::pair<uint32_t, uint32_t>> snd_banks(const SoundDriver* s);
std::string snd_report(const SoundDriver* s);
