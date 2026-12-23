#ifndef SGX_PNG_H
#define SGX_PNG_H
#include <stdbool.h>
#include <stdint.h>
/* "pixels": 4 bytes each, R, G, B, A; without "alpha" the last is left out */
bool png_write(const char *path, const uint8_t *pixels, unsigned width,
               unsigned height, bool alpha);
#endif
