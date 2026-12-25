// Position-independent 32-bit code learns its own address with "call next; next: pop reg",
// in most functions of the games. Under Rosetta that costs as much as a whole call. Once
// a library is in place the address is known, so the pair becomes "mov $next, reg; nop",
// which has the same length and changes nothing else.
#include "mac32.h"
#include <string.h>

// Length of the instruction at p, 0 if it is not one that compilers make.
static int length(const uint8_t *p)
{
	const uint8_t *s = p;
	int imm = 4, m = 0, i = 0;	// size of a full immediate; is there a ModRM byte; bytes of immediate
	for (;; p++) {
		if (*p == 0x66) imm = 2;
		else if (*p != 0xf0 && *p != 0xf2 && *p != 0xf3 && *p != 0x2e && *p != 0x3e && *p != 0x64 && *p != 0x65) break;
		if (p - s > 4) return 0;
	}
	const uint8_t b = *p++;
	if (b == 0x0f) {
		const uint8_t c = *p++;
		if (c >= 0x80 && c <= 0x8f) i = 4;
		else if (c == 0x38) p++, m = 1;
		else if (c == 0x3a) p++, m = 1, i = 1;
		else if (c == 0x05 || c == 0x06 || c == 0x08 || c == 0x09 || c == 0x0b || (c >= 0x30 && c <= 0x37) || c == 0x77 ||
		         (c >= 0xa0 && c <= 0xa2) || (c >= 0xa8 && c <= 0xaa) || (c >= 0xc8 && c <= 0xcf)) ;
		else {
			m = 1;
			if ((c >= 0x70 && c <= 0x73) || c == 0xa4 || c == 0xac || c == 0xba || c == 0xc2 || (c >= 0xc4 && c <= 0xc6)) i = 1;
		}
	}
	else if (b < 0x40) {
		if ((b & 7) < 4) m = 1;
		else if ((b & 7) == 4) i = 1;
		else if ((b & 7) == 5) i = imm;
	}
	else if (b < 0x62) ;
	else switch (b) {
	case 0x63: case 0x84 ... 0x8f: case 0xd0 ... 0xd3: case 0xd8 ... 0xdf: case 0xfe: case 0xff: m = 1; break;
	case 0x68: case 0xa9: case 0xb8 ... 0xbf: i = imm; break;
	case 0x69: case 0x81: case 0xc7: m = 1, i = imm; break;
	case 0x6a: case 0x70 ... 0x7f: case 0xa8: case 0xb0 ... 0xb7: case 0xcd: case 0xd4: case 0xd5: case 0xe0 ... 0xe7: case 0xeb: i = 1; break;
	case 0x6b: case 0x80: case 0x82: case 0x83: case 0xc0: case 0xc1: case 0xc6: m = 1, i = 1; break;
	case 0xa0 ... 0xa3: case 0xe8: case 0xe9: i = 4; break;
	case 0xc2: i = 2; break;
	case 0xc8: i = 3; break;
	case 0xf6: m = 1, i = (*p >> 3 & 7) < 2 ? 1 : 0; break;
	case 0xf7: m = 1, i = (*p >> 3 & 7) < 2 ? imm : 0; break;
	case 0x62: case 0x9a: case 0xc4: case 0xc5: case 0xea: return 0;
	default: break;
	}
	if (m) {
		const uint8_t r = *p++;
		const int mod = r >> 6;
		int base = r & 7;
		if (mod != 3 && base == 4) base = (*p++ & 7) == 5 ? 5 : 0;
		if (mod == 1) p++;
		else if (mod == 2 || (mod == 0 && base == 5)) p += 4;
	}
	return (int)(p - s) + i;
}

// Follows the instructions from the start of the function to the last pair, because the
// same bytes can also stand inside other instructions (movl $0, -24(%ebp); pop %ebx).
static uint32_t fix_function(uint8_t *f, uint8_t *end, g32 at)
{
	static const uint8_t call_next[5] = { 0xe8 };
	uint8_t *last = NULL;
	uint32_t n = 0;
	for (uint8_t *p = f; p + 6 <= end && (p = memchr(p, 0xe8, (size_t)(end - p - 5))); p++)
		if (!memcmp(p, call_next, 5) && (p[5] & 0xf8) == 0x58 && p[5] != 0x5c) last = p;
	if (!last) return 0;
	for (uint8_t *p = f; p <= last;) {
		if (!memcmp(p, call_next, 5) && (p[5] & 0xf8) == 0x58 && p[5] != 0x5c) {
			const g32 next = at + (g32)(p - f) + 5;
			p[0] = (uint8_t)(0xb8 | (p[5] & 7));
			memcpy(p + 1, &next, 4);
			p[5] = 0x90;
			p += 6, n++;
			continue;
		}
		const int len = length(p);
		if (!len) break;
		p += len;
	}
	return n;
}

// starts: the library's LC_FUNCTION_STARTS, distances as ULEB128 from the first address
uint32_t text_fix(g32 first, const uint8_t *starts, size_t nstarts, g32 text, uint32_t size)
{
	const uint8_t *s = starts, *e = starts + nstarts;
	uint32_t n = 0;
	g32 at = first, from = 0;
	for (;;) {
		uint32_t d = 0;
		for (int shift = 0; s < e; shift += 7) {
			d |= (uint32_t)(*s & 0x7f) << shift;
			if (!(*s++ & 0x80)) break;
		}
		const g32 to = d ? at + d : text + size;
		if (from && from >= text && to <= text + size && to > from) n += fix_function(G2H(from), G2H(to), from);
		if (!d) return n;
		at = from = to;
	}
}
