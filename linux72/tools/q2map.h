// Block map of the SteamOS image on the headset's internal storage, passed from Quest OS (q2pin export) to Stage 1 (q2dm).
// Text: "Q2MAP1 <file size> <pieces>", then "<byte offset on userdata> <length>" per piece, then "END <hash of everything before it>"; zero padded.
#pragma once
#include <stddef.h>
#include <stdint.h>
#define Q2MAP_SIZE 65536
static inline uint64_t q2map_hash(const char *p, size_t n)	// FNV-1a
{
	uint64_t h = 0xcbf29ce484222325ULL;
	while (n--) h = (h ^ (unsigned char)*p++) * 0x100000001b3ULL;
	return h;
}
