#ifndef ROM_AUDIO_H
#define ROM_AUDIO_H

// Fills the placeholder audio-bank metadata (ADPCM codebooks, loops and tuning)
// in gSoundDataADSR from the user-provided ROM. Called after rom_assets_load()
// and before audio_init(). No-op when the build already embedded real audio
// metadata (i.e. when the patch list is empty).
void rom_audio_patch(void);

#endif
