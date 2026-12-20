#pragma once
#include "host.h"

void bink_mix(float *out, uint32_t frames);
void bink_set_lead_frames(uint32_t lead);
extern const Api bink_apis[];
extern const int bink_api_count;
