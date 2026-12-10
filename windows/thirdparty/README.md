# Vendored ZIP dependencies

Unmodified upstream root-level C sources and headers; unused C implementations are omitted.
The exact compiled set is in `../sources.cmake` and the RNW `.vcxproj`. No downloads, package
manager, or external archiver are needed at build time or runtime. Both libraries use the
zlib license; their LICENSE files are included beside the sources.

| Library | Version | Source archive | SHA-256 |
|---|---|---|---|
| minizip-ng | 4.0.10 | https://codeload.github.com/zlib-ng/minizip-ng/tar.gz/refs/tags/4.0.10 | c362e35ee973fa7be58cc5e38a4a6c23cc8f7e652555daf4f115a9eb2d3a6be7 |
| zlib | 1.3.1 | https://zlib.net/fossils/zlib-1.3.1.tar.gz | 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23 |

Compile definitions: `HAVE_ZLIB`, `ZLIB_COMPAT`, `MZ_ZIP_NO_CRYPTO`,
`MZ_ZIP_NO_ENCRYPTION`, `HAVE_STDINT_H`, `HAVE_INTTYPES_H`, `_CRT_SECURE_NO_WARNINGS`.
Only store/deflate are enabled. The native Windows file streams use UTF-8 paths and 64-bit
offsets. The app's engine handles enumeration, path validation and chunked I/O itself instead
of minizip's general-purpose filesystem extraction helpers.
