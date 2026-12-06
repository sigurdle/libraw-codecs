/*
	Canon sRAW / mRAW (CR2) decoder -- WASM C++.

	This is a direct port of LibRaw's Canon sRAW path, all in `src/decoders/decoders_dcraw.cpp`
	(LibRaw master, read 2026-12-06):
	  `LibRaw::canon_sraw_load_raw`  -- slice walk, YCbCr placement, chroma interpolation, YCbCr -> RGB
	  `LibRaw::ljpeg_start`          -- the lossless-JPEG header walk (SOF3 / DHT / SOS / DRI)
	  `LibRaw::ljpeg_row`            -- the sRAW branch of the row decoder (its predictor chain)
	  `LibRaw::ljpeg_diff`, `LibRaw::getbithuff`, `LibRaw::make_decoder_ref`
	  and, from `src/metadata/canon.cpp`, the `sRAW_WB` macro that turns the ColorData sRAW levels
	  into `sraw_mul`
	  Copyright 2019-2026 LibRaw LLC (info@libraw.org)
	  LibRaw uses code from dcraw.c -- Dave Coffin's raw photo decoder,
	  dcraw.c is copyright 1997-2018 by Dave Coffin, dcoffin a cybercom o net.
	  LibRaw do not use RESTRICTED code from dcraw.c
	Modifications (the port described below): Copyright (C) 2026 Sigurd Lerstad, CDDL-1.0.
	LibRaw is dual-licensed **LGPL-2.1 or CDDL-1.0, at your option**; this port is distributed
	under the CDDL-1.0 election. See LICENSE.CDDL in this directory, and PROVENANCE.md for the
	full attribution and what was changed. Same route as plugins/canoncrx and plugins/olympusorf:
	the codec lives in its OWN isolated .wasm, separately built and replaceable.

	Why a codec and not the shared libjpeg-turbo the Bayer CR2 uses: Canon's sRAW stream is a
	lossless JPEG whose first component is subsampled (H=2, and V=2 on the sRAW1 bodies), and
	LibRaw decodes it as a flat row of MCUs whose luma samples predict from the PREVIOUS luma
	sample (the `spred` chain below) -- not the 2-D component planes a standard decoder builds.
	The MCU order is also what the CR2 slice walk scatters, so the decode, the slice walk and the
	conversion are one piece.

	The algorithm -- header walk, Huffman tables (the sRAW table duplication), predictor chain,
	slice walk, the chroma interpolation, the two YCbCr -> RGB formulas and the sraw_mul scaling --
	is carried over VERBATIM. Only LibRaw's framework was replaced:
	  - `fread` / `fgetc(ifp)` over the open file -> bounded reads from the strip held in memory;
	    past its end a read returns EOF, exactly as at the end of the file.
	  - getbithuff's thread-local state (`tls->getbits`) and `zero_after_ff` -> a `BitReader`.
	  - `image` (LibRaw's short[4] per pixel buffer) -> the caller's buffer, 4 shorts per pixel.
	  - `cr2_slice`, `raw_width`, `width`, `height`, `unique_id`, `model2`'s parsed firmware
	    version and the four ColorData sRAW levels (read by the caller at LibRaw's offset) ->
	    arguments; the sRAW_WB scaling runs here.
	  - `(rp[2] << 11)` on a possibly negative short -> `rp[2] * 2048`, the same value without
	    shifting a negative int.
	  - `derror()` (LibRaw's non-fatal "data error") -> a count returned to the caller.
	  - `throw LIBRAW_EXCEPTION_IO_CORRUPT` -> a negative return.
	  - `checkCancel()` -> dropped; a WASM call runs to completion.
	  - LIBRAW_RAWSPECIAL_SRAW_NO_RGB / _NO_INTERPOLATE (caller options) -> not carried; the
	    default path (interpolate, convert to RGB) is the only one.
	  - `load_flags & 256` (the SensorInfo size reset of open.cpp) -> the caller passes the
	    width/height it resolved; `load_flags & 512` (derror suppression) -> never set for CR2.

	Boundary (extern "C", prefixed _ on the JS side; see sraw_decode_core.js):
	  int sraw_decode(const uint8_t *strip, uint32_t size, int slice0, int slice1, int slice2,
	                  int raw_width, int width, int height, uint32_t unique_id, int fw_version,
	                  const uint16_t *wb_rggb, int16_t *out);
	    wb_rggb is the four ColorData sRAW levels as stored: R, G1, G2, B.
	    out is width * height * 4 shorts: R, G, B, (unused) per pixel -- camera RGB scaled by
	    sraw_mul and clipped to 15 bits, LibRaw's `image` after load_raw. Returns the data-error
	    count (>= 0), or < 0 on a stream LibRaw rejects.
*/

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>

typedef unsigned short ushort;
typedef unsigned char uchar;

#define FORC(cnt) for (c = 0; c < cnt; c++)
#define FORC3 FORC(3)
#define FORC4 FORC(4)
#define LIM(x, min, max) ((x) < (min) ? (min) : (x) > (max) ? (max) : (x))
#define CLIP15(x) LIM((int)(x), 0, 32767)
#define RGGB_2_RGBG(q) (q ^ (q >> 1))

// LibRaw's CanonID values used by canon_sraw_load_raw (libraw_cameraids.h).
static const uint32_t CanonID_EOS_5D_Mark_II = 0x80000218u;
static const uint32_t CanonID_EOS_7D = 0x80000250u;
static const uint32_t CanonID_EOS_50D = 0x80000261u;
static const uint32_t CanonID_EOS_1D_Mark_IV = 0x80000281u;
static const uint32_t CanonID_EOS_60D = 0x80000287u;

struct Stream {
	const uchar *p;
	uint32_t size, pos;
	int getc() { return pos < size ? p[pos++] : EOF; }
	uint32_t read(uchar *dst, uint32_t n) {
		uint32_t k = size - pos < n ? size - pos : n;
		memcpy(dst, p + pos, k); pos += k; return k;
	}
};

struct BitReader {
	Stream *s;
	unsigned bitbuf;
	int vbits, reset;
	int zero_after_ff;
	int errors;
};

struct jhead {
	int algo, bits, high, wide, clrs, sraw, psv, restart, vpred[6];
	ushort quant[64], idct[64], *huff[20], *free[20], *row;
};

static unsigned getbithuff(BitReader *b, int nbits, ushort *huff)
{
	unsigned c;
	if (nbits > 25) return 0;
	if (nbits < 0) return b->bitbuf = b->vbits = b->reset = 0;
	if (nbits == 0 || b->vbits < 0) return 0;
	while (!b->reset && b->vbits < nbits && (c = (unsigned)b->s->getc()) != (unsigned)EOF &&
	       !(b->reset = b->zero_after_ff && c == 0xff && b->s->getc()))
	{
		b->bitbuf = (b->bitbuf << 8) + (uchar)c;
		b->vbits += 8;
	}
	c = b->vbits == 0 ? 0 : b->bitbuf << (32 - b->vbits) >> (32 - nbits);
	if (huff) {
		b->vbits -= huff[c] >> 8;
		c = (uchar)huff[c];
	} else
		b->vbits -= nbits;
	if (b->vbits < 0) b->errors++;
	return c;
}
#define getbits(n) getbithuff(b, n, 0)
#define gethuff(h) getbithuff(b, *h, h + 1)

static ushort *make_decoder_ref(const uchar **source)
{
	int max, len, h, i, j;
	const uchar *count;
	ushort *huff;

	count = (*source += 16) - 17;
	for (max = 16; max && !count[max]; max--)
		;
	huff = (ushort *)calloc(1 + (1 << max), sizeof *huff);
	huff[0] = max;
	for (h = len = 1; len <= max; len++)
		for (i = 0; i < count[len]; i++, ++*source)
			for (j = 0; j < 1 << (max - len); j++)
				if (h <= 1 << max)
					huff[h++] = len << 8 | **source;
	return huff;
}

// LibRaw::ljpeg_start with info_only = 0 and dng_version = 0.
static int ljpeg_start(Stream *s, BitReader *b, jhead *jh)
{
	ushort c, tag, len;
	int cnt = 0;
	uchar *data = (uchar *)malloc(0x10000);
	const uchar *dp;

	memset(jh, 0, sizeof *jh);
	jh->restart = INT_MAX;
	if (s->read(data, 2) != 2 || data[1] != 0xd8) { free(data); return 0; }
	do {
		if (s->pos >= s->size) { free(data); return 0; }
		if (cnt++ > 1024) { free(data); return 0; }
		if (s->read(data, 4) != 4) { free(data); return 0; }
		tag = data[0] << 8 | data[1];
		len = (data[2] << 8 | data[3]) - 2;
		if (tag <= 0xff00) { free(data); return 0; }
		if (s->read(data, len) != len) { free(data); return 0; }
		switch (tag) {
		case 0xffc3: // start of frame; lossless, Huffman
			jh->sraw = ((data[7] >> 4) * (data[7] & 15) - 1) & 3;
			/* fallthrough */
		case 0xffc1:
		case 0xffc0:
			jh->algo = tag & 0xff;
			jh->bits = data[0];
			jh->high = data[1] << 8 | data[2];
			jh->wide = data[3] << 8 | data[4];
			jh->clrs = data[5] + jh->sraw;
			if (len == 9) s->getc();
			break;
		case 0xffc4: // define Huffman tables
			for (dp = data; dp < data + len && !((c = *dp++) & -20);)
				jh->free[c] = jh->huff[c] = make_decoder_ref(&dp);
			break;
		case 0xffda: // start of scan
			jh->psv = data[1 + data[0] * 2];
			jh->bits -= data[3 + data[0] * 2] & 15;
			break;
		case 0xffdb:
			FORC(64) jh->quant[c] = data[c * 2 + 1] << 8 | data[c * 2 + 2];
			break;
		case 0xffdd:
			jh->restart = data[0] << 8 | data[1];
		}
	} while (tag != 0xffda);
	free(data);
	if (jh->bits > 16 || jh->clrs > 6 || !jh->bits || !jh->high || !jh->wide || !jh->clrs)
		return 0;
	if (!jh->huff[0]) return 0;
	FORC(19) if (!jh->huff[c + 1]) jh->huff[c + 1] = jh->huff[c];
	if (jh->sraw) {
		FORC(4) jh->huff[2 + c] = jh->huff[1];
		FORC(jh->sraw) jh->huff[1 + c] = jh->huff[0];
	}
	jh->row = (ushort *)calloc(jh->wide * jh->clrs, 16);
	b->zero_after_ff = 1;
	return 1;
}

static void ljpeg_end(jhead *jh)
{
	int c;
	FORC4 if (jh->free[c]) free(jh->free[c]);
	free(jh->row);
}

// LibRaw::ljpeg_diff with dng_version = 0. `bad` is set where upstream throws.
static int ljpeg_diff(BitReader *b, ushort *huff, int *bad)
{
	int len, diff;
	if (!huff) { *bad = 1; return 0; }
	len = gethuff(huff);
	if (len == 16) return -32768;
	diff = getbits(len);
	if ((diff & (1 << (len - 1))) == 0)
		diff -= (1 << len) - 1;
	return diff;
}

// LibRaw::ljpeg_row, the sRAW branch (jh->sraw != 0; the unrolled Bayer path is not reached).
static ushort *ljpeg_row(Stream *s, BitReader *b, int jrow, jhead *jh, int *bad)
{
	int col, c, diff, pred, spred = 0;
	ushort mark = 0, *row[3];

	if (jh->restart != 0 && jrow * jh->wide % jh->restart == 0) {
		FORC(6) jh->vpred[c] = 1 << (jh->bits - 1);
		if (jrow) {
			s->pos = s->pos >= 2 ? s->pos - 2 : 0;    // fseek(ifp, -2, SEEK_CUR)
			do
				mark = (mark << 8) + (c = s->getc());
			while (c != EOF && mark >> 4 != 0xffd);
		}
		getbits(-1);
	}
	FORC3 row[c] = jh->row + jh->wide * jh->clrs * ((jrow + c) & 1);
	for (col = 0; col < jh->wide; col++)
		FORC(jh->clrs) {
			diff = ljpeg_diff(b, jh->huff[c], bad);
			if (*bad) return row[2];
			if (jh->sraw && c <= jh->sraw && (col | c))
				pred = spred;
			else if (col)
				pred = row[0][-jh->clrs];
			else
				pred = (jh->vpred[c] += diff) - diff;
			if (jrow && col)
				switch (jh->psv) {
				case 1: break;
				case 2: pred = row[1][0]; break;
				case 3: pred = row[1][-jh->clrs]; break;
				case 4: pred = pred + row[1][0] - row[1][-jh->clrs]; break;
				case 5: pred = pred + ((row[1][0] - row[1][-jh->clrs]) >> 1); break;
				case 6: pred = row[1][0] + ((pred - row[1][-jh->clrs]) >> 1); break;
				case 7: pred = (pred + row[1][0]) >> 1; break;
				default: pred = 0;
				}
			if ((**row = pred + diff) >> jh->bits)
				b->errors++;
			if (c <= jh->sraw)
				spred = **row;
			row[0]++;
			row[1]++;
		}
	return row[2];
}

extern "C" int sraw_decode(const uint8_t *strip, uint32_t size, int slice0, int slice1, int slice2,
                           int raw_width, int width, int height, uint32_t unique_id, int ver,
                           const uint16_t *wb_rggb, int16_t *out)
{
	(void)slice2;
	if (!strip || !out || !wb_rggb || width <= 0 || height <= 0 || raw_width < width) return -1;
	Stream s = { strip, size, 0 };
	BitReader bits = { &s, 0, 0, 0, 0, 0 };
	BitReader *b = &bits;
	jhead jh;
	short *rp = 0, (*ip)[4];
	int jwide, slice, scol, ecol, row, col, jrow = 0, jcol = 0, pix[3], c;
	int hue;
	int bad = 0;
	const int cr2_slice[3] = { slice0, slice1, slice2 };
	short (*image)[4] = (short (*)[4])out;

	// LibRaw's sRAW_WB macro (src/metadata/canon.cpp, ColorData tag 0x4001): the four sRAW levels,
	// stored R, G1, G2, B, go to sraw_mul in RGGB_2_RGBG order and are scaled by their own
	// maximum / 1024.
	ushort sraw_mul[4];
	float sraw_mul_max = 0.f;
	FORC4 {
		sraw_mul[RGGB_2_RGBG(c)] = wb_rggb[c];
		if ((float)sraw_mul[RGGB_2_RGBG(c)] > sraw_mul_max)
			sraw_mul_max = (float)sraw_mul[RGGB_2_RGBG(c)];
	}
	sraw_mul_max /= 1024.f;
	FORC4 sraw_mul[c] = (ushort)((float)sraw_mul[c] * sraw_mul_max);

	if (!ljpeg_start(&s, b, &jh) || jh.clrs < 4) return -2;
	jwide = (jh.wide >>= 1) * jh.clrs;
	if (jwide < 32 || jwide > 65535) { ljpeg_end(&jh); return -3; }

	for (ecol = slice = 0; slice <= cr2_slice[0]; slice++) {
		scol = ecol;
		ecol += cr2_slice[1] * 2 / jh.clrs;
		if (!cr2_slice[0] || ecol > raw_width - 1)
			ecol = raw_width & -2;
		for (row = 0; row < height; row += (jh.clrs >> 1) - 1) {
			ip = (short (*)[4])image + row * width;
			for (col = scol; col < ecol; col += 2, jcol += jh.clrs) {
				if ((jcol %= jwide) == 0) {
					rp = (short *)ljpeg_row(&s, b, jrow++, &jh, &bad);
					if (bad) { ljpeg_end(&jh); return -4; }
				}
				if (col >= width)
					continue;
				FORC(jh.clrs - 2)
				ip[col + (c >> 1) * width + (c & 1)][0] = rp[jcol + c];
				ip[col][1] = rp[jcol + jh.clrs - 2] - 16384;
				ip[col][2] = rp[jcol + jh.clrs - 1] - 16384;
			}
		}
	}

	hue = (jh.sraw + 1) << 2;
	if (unique_id >= 0x80000281u || (unique_id == 0x80000218u && ver > 1000006))
		hue = jh.sraw << 1;
	ip = (short (*)[4])image;
	rp = ip[0];
	for (row = 0; row < height; row++, ip += width) {
		if (row & (jh.sraw >> 1)) {
			for (col = 0; col < width; col += 2)
				for (c = 1; c < 3; c++)
					if (row == height - 1)
						ip[col][c] = ip[col - width][c];
					else
						ip[col][c] = (ip[col - width][c] + ip[col + width][c] + 1) >> 1;
		}
		for (col = 1; col < width; col += 2)
			for (c = 1; c < 3; c++)
				if (col == width - 1)
					ip[col][c] = ip[col - 1][c];
				else
					ip[col][c] = (ip[col - 1][c] + ip[col + 1][c] + 1) >> 1;
	}
	for (; rp < ip[0]; rp += 4) {
		if ((unique_id == CanonID_EOS_5D_Mark_II) ||
		    (unique_id == CanonID_EOS_7D) ||
		    (unique_id == CanonID_EOS_50D) ||
		    (unique_id == CanonID_EOS_1D_Mark_IV) ||
		    (unique_id == CanonID_EOS_60D))
		{
			rp[1] = (rp[1] << 2) + hue;
			rp[2] = (rp[2] << 2) + hue;
			pix[0] = rp[0] + ((50 * rp[1] + 22929 * rp[2]) >> 14);
			pix[1] = rp[0] + ((-5640 * rp[1] - 11751 * rp[2]) >> 14);
			pix[2] = rp[0] + ((29040 * rp[1] - 101 * rp[2]) >> 14);
		}
		else
		{
			if (unique_id < CanonID_EOS_5D_Mark_II)
				rp[0] -= 512;
			pix[0] = rp[0] + rp[2];
			pix[2] = rp[0] + rp[1];
			pix[1] = rp[0] + ((-778 * rp[1] - (rp[2] * 2048)) >> 12);
		}
		FORC3 rp[c] = CLIP15(pix[c] * sraw_mul[c] >> 10);
	}
	ljpeg_end(&jh);
	return bits.errors;
}
