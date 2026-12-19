/* SPDX-License-Identifier: CC0-1.0 */
/* Freestanding port shim for minimp3: use Gatehouse's memory helpers. */
#ifndef MINIMP3_PORT_H
#define MINIMP3_PORT_H

void *gh_memcpy(void *d, const void *s, unsigned long long n);
void *gh_memset(void *d, int c, unsigned long long n);
void *gh_memmove(void *d, const void *s, unsigned long long n);
int gh_memcmp(const void *a, const void *b, unsigned long long n);

#define memcpy gh_memcpy
#define memset gh_memset
#define memmove gh_memmove
#define memcmp gh_memcmp
#define MINIMP3_NO_SIMD 1

#endif
