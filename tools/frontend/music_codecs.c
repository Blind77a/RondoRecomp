/* The decoders custom music (music.c) reads the player's files with: stb_vorbis (Ogg Vorbis,
 * third_party/stb_vorbis, public domain or MIT) and dr_mp3, dr_flac and dr_wav
 * (third_party/dr_libs, public domain or MIT-0). Compiled on their own, warnings off. */
#include "stb_vorbis.c"
#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"
#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"
