/*
 * Isolated compilation unit for public-domain stb_vorbis (nothings/stb)
 * configured for streaming pushdata decoding with a fixed PSRAM arena:
 *   - No stdio / FILE I/O
 *   - No pulldata API
 *   - No integer conversion tables (we convert float -> int16 during resampling)
 *   - Max 2 channels (mono / stereo)
 */
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PULLDATA_API
#define STB_VORBIS_NO_INTEGER_CONVERSION
#define STB_VORBIS_MAX_CHANNELS 2
#include "../third_party/stb_vorbis.c"
