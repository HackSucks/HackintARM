# minimp3

A single-header MPEG-1/2 Layer III decoder used by Gatehouse for
`startup.mp3`.  Upstream: <https://github.com/lieff/minimp3>.

The upstream header is dedicated to the public domain under CC0 1.0; see
`LICENSE`.  `minimp3_port.h` is a local freestanding shim (also CC0) that maps
the decoder's `memcpy`/`memset`/`memmove` calls to Gatehouse's implementations
and disables SIMD so the loader has no target-specific runtime dependency.
