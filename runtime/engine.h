#pragma once

// Uncapped race framerate and longer draw distance.
void EngineInstall();

// Storm lightning flashes (Extras > Quality of life; [render] storm_flash, off by default).
bool EngineStormFlash();
void EngineSetStormFlash(bool on);
// Canned spins (Extras > Quality of life; [physics] reduce_canned_spins: 1 = canned spins OFF, the default).
bool EngineSpinReduce();
void EngineSetSpinReduce(bool on);
// Texture filtering in 3D (Graphics setup; [render] texture_filter, on by default).
bool EngineTexFilter();
void EngineSetTexFilter(bool on);
