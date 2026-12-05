/* The C entry points libs/codec/cellAtrac.c calls an ATRAC3plus decoder through. This tree holds no decoder:
 * at3_stub.c answers them. ps3recomp's own (MIT). */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void* at3p_open(int channels, int* block_align);
void  at3p_close(void* dec);
void  at3p_flush(void* dec);
/* Decodes one frame into planar float (right unused for mono). Returns bytes
 * consumed or < 0 on error; *samples gets the per-channel count. */
int   at3p_decode(void* dec, float* left, float* right, int* samples,
                  const uint8_t* frame, int frame_bytes);
#ifdef __cplusplus
}
#endif
