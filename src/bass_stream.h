#pragma once
#include <cstdint>

namespace gta {
uint32_t bassStreamCreate(const char* url);
uint32_t bassStreamCreateFile(const char* hostPath);   // local audio file (CLEO audio plugin)
void bassStreamPlay(uint32_t h);
void bassStreamStop(uint32_t h);
void bassStreamFree(uint32_t h);
void bassStreamSet3D(uint32_t h, const float* pos, float minD, float maxD, bool setAttrs);
bool bassStreamValid(uint32_t h);
int bassStreamState(uint32_t h);                      // BASS_ACTIVE_*: 0 stopped, 1 playing, 3 paused
double bassStreamSeconds(uint32_t h);                 // play position
double bassStreamDuration(uint32_t h);
void bassStreamSeek(uint32_t h, double seconds);
void bassStreamSetVolume(uint32_t h, float v);
float bassStreamVolume(uint32_t h);
void bassStreamSetLoop(uint32_t h, bool loop);
bool bassStreamLoop(uint32_t h);
void bassSetListener(const float* pos);
}  // namespace gta
