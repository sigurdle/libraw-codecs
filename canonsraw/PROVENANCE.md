# Provenance -- Canon sRAW / mRAW (CR2) decoder

`sraw_decode.cpp` is a **port of LibRaw's Canon sRAW path**, not an independent implementation.

**Upstream:** LibRaw master (read 2026-12-06):
`src/decoders/decoders_dcraw.cpp` -- `LibRaw::canon_sraw_load_raw`, `LibRaw::ljpeg_start`, the sRAW
branch of `LibRaw::ljpeg_row`, `LibRaw::ljpeg_diff`, `LibRaw::getbithuff`, `LibRaw::make_decoder_ref`;
`src/metadata/canon.cpp` -- the `sRAW_WB` macro (ColorData sRAW levels -> `sraw_mul`).
The size rules the caller applies (TIFFReader.js) follow `src/metadata/tiff.cpp` and
`src/metadata/identify.cpp` (the `tiff_bps == 15` Canon branch).
**Copyright:** (C) 2019-2026 LibRaw LLC; LibRaw uses code from dcraw.c, (C) 1997-2018 Dave Coffin
(LibRaw does not use dcraw's RESTRICTED code)
**Modifications:** (C) 2026 Sigurd Lerstad
**License:** LibRaw is dual-licensed -- **GNU LGPL 2.1** *or* **CDDL 1.0**, at the recipient's option.
**Our election: CDDL 1.0.** The full text is in `LICENSE.CDDL` alongside this file.

## What that obliges us to do

CDDL is *file-scoped* copyleft. `sraw_decode.cpp` and any modification to it stay under CDDL and
must be made available in source form; it may be combined into a Larger Work under other terms.

* Keep this file, `LICENSE.CDDL`, and the attribution header inside `sraw_decode.cpp` intact.
* Keep the decoder in **its own `.wasm`**, built by `build.sh` from the source in this directory.
* Any bug fix or change to `sraw_decode.cpp` remains CDDL and stays published.
* The Source Code form is public at https://github.com/sigurdle/libraw-codecs, synced by
  `tools/publish-libraw-codecs.mjs`; the application's About box links it.

Same route as `plugins/canoncrx` and `plugins/olympusorf`.

## Why a codec, not the shared libjpeg-turbo

A Bayer CR2 decodes through the app's libjpeg-turbo. An sRAW cannot: its first component is
subsampled (H=2; V=2 on the sRAW1 bodies) and LibRaw reads the stream as a flat row of MCUs whose
luma samples predict from the previous luma sample, then scatters MCUs by the CR2 slice walk. The
YCbCr -> RGB conversion and the chroma interpolation are LibRaw's too, so the whole piece lives here.

## What was changed from upstream

The algorithm is carried over **verbatim**. Only LibRaw's framework was replaced:

| Upstream | Here | Why |
| --- | --- | --- |
| `fread` / `fgetc(ifp)` | bounded reads from the strip in memory, `EOF` past its end | the caller holds the strip |
| `tls->getbits`, `zero_after_ff` | a `BitReader` passed explicitly | no LibRaw object, single-threaded |
| `image` (short[4] per pixel) | the caller's buffer, 4 shorts per pixel | no LibRaw image buffer |
| `cr2_slice`, `raw_width`, `width`, `height`, `unique_id`, `model2` firmware version | arguments | no LibRaw object |
| `sraw_mul` read in `parseCanonMakernotes` | the four ColorData levels are an argument; the `sRAW_WB` scaling runs here | the caller reads the MakerNote |
| `(rp[2] << 11)` | `rp[2] * 2048` | the same value without shifting a negative int |
| `derror()` | counted, returned | upstream's `derror` is a non-fatal warning too |
| `throw LIBRAW_EXCEPTION_IO_CORRUPT` | a negative return | built with `-fno-exceptions` |
| `checkCancel()` | dropped | a WASM call runs to completion |
| `LIBRAW_RAWSPECIAL_SRAW_NO_RGB` / `_NO_INTERPOLATE` | not carried | only the default path is used |
| `load_flags & 256` / `& 512` | not carried | the caller passes the resolved size; 512 is never set for CR2 |
