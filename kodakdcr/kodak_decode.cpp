/*
	Kodak DCR "65000" raw decoder -- WASM C++.

	This is a direct port of LibRaw's Kodak 65000 decoder (`LibRaw::kodak_65000_decode` and
	`LibRaw::kodak_65000_load_raw` in `src/decoders/kodak_decoders.cpp`, and the curve extension of
	`LibRaw::linear_table` in `src/utils/curves.cpp`, LibRaw master 2026):
	  Copyright 2019-2026 LibRaw LLC (info@libraw.org)
	  LibRaw uses code from dcraw.c -- Dave Coffin's raw photo decoder,
	  dcraw.c is copyright 1997-2018 by Dave Coffin, dcoffin a cybercom o net.
	  LibRaw do not use RESTRICTED code from dcraw.c
	Modifications (the port described below): Copyright (C) 2026 Sigurd Lerstad, CDDL-1.0.
	LibRaw is dual-licensed **LGPL-2.1 or CDDL-1.0, at your option**; this port is distributed
	under the CDDL-1.0 election. See LICENSE.CDDL in this directory, and PROVENANCE.md for the
	full attribution and what was changed. Same route as plugins/canoncrx, plugins/fujicompressed
	and plugins/olympusorf: the codec lives in its OWN isolated .wasm, separately built and
	replaceable.

	The algorithm -- the per-block nibble length table, the 12-bit escape for a table that does not
	fit, the bit reader's 32-bit refill order, the sign rule, the two-phase predictor reset every 256
	columns and the linearization curve lookup -- is carried over VERBATIM. Only LibRaw's framework
	was replaced:
	  - `fgetc(ifp)` over the open file -> a bounded read from the strip held in memory; past its end
	    it returns EOF (-1), exactly as the file read would at the end of the file.
	  - `ftell` / `fseek(save)` in the escape path -> the reader's own position.
	  - `read_shorts` (byte order from the file) -> a 16-bit read in the order the caller passes.
	  - `curve[]` filled by `linear_table` -> built here from the table the caller passes (empty =
	    LibRaw's default identity curve).
	  - `RAW(row, col)` / `raw_image` -> the caller's output buffer, `width` samples per row.
	  - `derror()` (LibRaw's non-fatal "data error") -> a count returned to the caller.
	  - `checkCancel()` -> dropped; a WASM call runs to completion.

	Boundary (extern "C", prefixed _ on the JS side; see kodak_decode_core.js):
	  int kodak_65000_decode_raw(const uint8_t *strip, uint32_t size, int width, int height,
	                             int bigEndian, const uint16_t *table, int tableLen, uint16_t *out);
	    out is width * height samples. Returns the data-error count (>= 0), or -1 on bad arguments.
*/

#include <stdint.h>
#include <string.h>
#include <stdlib.h>

typedef unsigned short ushort;
typedef unsigned char uchar;
typedef long long INT64;

#define MIN(a, b) ((a) < (b) ? (a) : (b))

struct Reader
{
  const uchar *data;
  uint32_t size, pos;
  int bigEndian;
};

static inline int fgetc_mem(Reader *r)
{
  return r->pos < r->size ? r->data[r->pos++] : -1; // EOF
}

// LibRaw::read_shorts for one value, in the file's byte order (EOF bytes read as 0xff, as fread
// leaves them undefined; upstream never reaches the end here on a well-formed strip).
static ushort read_short(Reader *r)
{
  int a = fgetc_mem(r) & 0xff, b = fgetc_mem(r) & 0xff;
  return r->bigEndian ? (ushort)(a << 8 | b) : (ushort)(b << 8 | a);
}

// LibRaw::kodak_65000_decode
static int kodak_65000_decode(Reader *r, short *out, int bsize)
{
  uchar c, blen[768];
  ushort raw[6];
  INT64 bitbuf = 0;
  int bits = 0, i, j, len, diff;
  uint32_t save;
  save = r->pos;
  bsize = (bsize + 3) & -4;
  for (i = 0; i < bsize; i += 2)
  {
    c = (uchar)fgetc_mem(r);
    if ((blen[i] = c & 15) > 12 || (blen[i + 1] = c >> 4) > 12)
    {
      r->pos = save;
      for (i = 0; i < bsize; i += 8)
      {
        for (j = 0; j < 6; j++)
          raw[j] = read_short(r);
        out[i] = raw[0] >> 12 << 8 | raw[2] >> 12 << 4 | raw[4] >> 12;
        out[i + 1] = raw[1] >> 12 << 8 | raw[3] >> 12 << 4 | raw[5] >> 12;
        for (j = 0; j < 6; j++)
          out[i + 2 + j] = raw[j] & 0xfff;
      }
      return 1;
    }
  }
  if ((bsize & 7) == 4)
  {
    bitbuf = fgetc_mem(r) << 8;
    bitbuf += fgetc_mem(r);
    bits = 16;
  }
  for (i = 0; i < bsize; i++)
  {
    len = blen[i];
    if (bits < len)
    {
      for (j = 0; j < 32; j += 8)
        bitbuf += (INT64)fgetc_mem(r) << (bits + (j ^ 8));
      bits += 32;
    }
    diff = bitbuf & (0xffff >> (16 - len));
    bitbuf >>= len;
    bits -= len;
    if (len > 0 && (diff & (1 << (len - 1))) == 0)
      diff -= (1 << len) - 1;
    out[i] = diff;
  }
  return 0;
}

extern "C" int kodak_65000_decode_raw(const uint8_t *strip, uint32_t size, int width, int height,
                                      int bigEndian, const uint16_t *table, int tableLen,
                                      uint16_t *out)
{
  if (!strip || !out || width <= 0 || height <= 0 || tableLen < 0 || (tableLen > 0 && !table))
    return -1;

  // LibRaw's curve: identity by default (identify), else linear_table -- the table, its last
  // entry repeated to 0x10000.
  ushort *curve = (ushort *)malloc(0x10000 * sizeof(ushort));
  if (!curve)
    return -1;
  int i;
  if (tableLen > 0x10000)
    tableLen = 0x10000;
  if (tableLen < 1)
    for (i = 0; i < 0x10000; i++)
      curve[i] = (ushort)i;
  else
  {
    memcpy(curve, table, tableLen * sizeof(ushort));
    for (i = tableLen; i < 0x10000; i++)
      curve[i] = curve[i - 1];
  }

  Reader r = {strip, size, 0, bigEndian};
  int errors = 0;

  // LibRaw::kodak_65000_load_raw
  short buf[272]; /* 264 looks enough */
  int row, col, len, pred[2], ret;
  for (row = 0; row < height; row++)
  {
    for (col = 0; col < width; col += 256)
    {
      pred[0] = pred[1] = 0;
      len = MIN(256, width - col);
      ret = kodak_65000_decode(&r, buf, len);
      for (i = 0; i < len; i++)
      {
        int idx = ret ? buf[i] : (pred[i & 1] += buf[i]);
        if (idx >= 0 && idx < 0xffff)
        {
          if ((out[row * width + col + i] = curve[idx]) >> 12)
            errors++;
        }
        else
          errors++;
      }
    }
  }
  free(curve);
  return errors;
}
