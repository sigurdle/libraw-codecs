# Provenance -- Kodak DCR (compression 65000) decoder

`kodak_decode.cpp` is a **port of LibRaw's Kodak 65000 decoder**, not an independent implementation.

**Upstream:** LibRaw master (2026), `src/decoders/kodak_decoders.cpp` -- `LibRaw::kodak_65000_decode`
and `LibRaw::kodak_65000_load_raw` -- and the curve extension of `LibRaw::linear_table`
(`src/utils/curves.cpp`). The algorithm is unchanged from LibRaw 0.21.4.
**Copyright:** (C) 2019-2026 LibRaw LLC; LibRaw uses code from dcraw.c, (C) 1997-2018 Dave Coffin
(LibRaw does not use dcraw's RESTRICTED code)
**Modifications:** (C) 2026 Sigurd Lerstad
**License:** LibRaw is dual-licensed -- **GNU LGPL 2.1** *or* **CDDL 1.0**, at the recipient's option.
**Our election: CDDL 1.0.** The full text is in `LICENSE.CDDL` alongside this file.

## What that obliges us to do

CDDL is *file-scoped* copyleft. `kodak_decode.cpp` and any modification to it stay under CDDL and
must be made available in source form; it may be combined into a Larger Work under other terms.

* Keep this file, `LICENSE.CDDL`, and the attribution header inside `kodak_decode.cpp` intact.
* Keep the decoder in **its own `.wasm`**, built by `build.sh` from the source in this directory.
* Any bug fix or change to `kodak_decode.cpp` remains CDDL and stays published.
* The Source Code form is public at https://github.com/sigurdle/libraw-codecs, synced by
  `tools/publish-libraw-codecs.mjs`; the application's About box links it.

Same route as `plugins/canoncrx`, `plugins/fujicompressed` and `plugins/olympusorf`.

## What was changed from upstream

The algorithm is carried over **verbatim**: the per-block nibble length table, the 12-bit escape for a
table that does not fit, the bit reader's 32-bit refill order, the sign rule, the two-phase predictor
reset every 256 columns and the curve lookup. Only LibRaw's framework was replaced:

| Upstream | Here | Why |
| --- | --- | --- |
| `fgetc(ifp)` | a bounded read from the bytes in memory, `EOF` past their end | the caller holds the file from the strip on |
| `ftell` / `fseek(save)` in the escape path | the reader's own position | no file object |
| `read_shorts` (file byte order) | a 16-bit read in the order the caller passes | no LibRaw object |
| `curve[]` filled by `linear_table` | built from the table the caller passes; none = identity (LibRaw's default) | the caller reads the Kodak IFD |
| `RAW(row, col)` / `raw_image` | the caller's output buffer, `width` samples per row | no LibRaw image buffer |
| `derror()` | counted, returned | upstream's `derror` is a non-fatal warning too |
| `checkCancel()` | dropped | a WASM call runs to completion |

Where the decoder's parameters come from -- the linearization table, white balance, crop and levels,
all in the Kodak IFD -- is the application's own reading of the file (`helpers/raw/Kodak.js`), not
ported code.

## Verification

`tests/RawKodak.test.js` decodes `Kodak_DCSPro14n.dcr` (raw.pixls.us) through this module with 0 data
errors and compares every one of its 13.6 M sites with LibRaw's `unprocessed_raw -T` and dcraw's `-D -4 -T`.
Both oracle builds (emscripten, `D:/dev/tools/libraw`, `D:/dev/tools/dcraw`) read the big-endian file's
linearization table through an in-place `swab` that leaves each entry's low byte in both halves, so their
mosaic is `(ours & 0xff) * 257` -- at all 13.6 M sites, 0 differ. That pins the decoded indices exactly;
the table is the file's own (tag 0x090d, read big-endian, 0..3700).
