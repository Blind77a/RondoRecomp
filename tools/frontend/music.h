/* Custom music (Audio > Custom music; Audio > Open music folder opens its folder): recordings of the player's own in place of the
 * disc's CD audio tracks (the stage music, the intro, the title, the story scenes). The files
 * are music/trackNN.ogg, .mp3, .flac or .wav in the profile folder (where settings.ini is), NN
 * the disc's track number (3-21; track07.ogg or track7.ogg); a track without one plays from
 * the disc. Only the CD audio changes: the chip music the game plays itself (the boss rooms,
 * the jingles) and the voices stay as they are.
 *
 * A file plays from its start whenever the game starts its track, and follows the game's play:
 * a track the game repeats repeats (from the file's LOOPSTART tag if it has one, Ogg / FLAC
 * comments LOOPSTART and LOOPLENGTH or LOOPEND in samples, or a WAV's sampler loop; else from
 * its start), a track played once stops where the game stops it (a shorter file ends in
 * silence), and the game's fades fade it. Any sample rate and channel count; resampled to the
 * game's 44.1 kHz. A save state or rewind picks the file up at the same time into the track.
 * No SDL here, so the headless tool uses it too (rondo_headless --music DIR). */
#pragma once

#include <stdbool.h>

/* The folder with the trackNN files (its path ending in a separator). Finds them (logged as
 * [music] lines) and attaches the source (pce_set_cdda_source); called again, looks again.
 * Returns how many tracks have a file. */
int music_init(const char *dir);
/* On (the default) or off: off, every track plays from the disc. */
void music_enable(bool on);
/* How many tracks had a file when music_init last looked. */
int music_count(void);
