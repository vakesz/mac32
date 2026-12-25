// The math of a model's bones, two numbers at a time. A game with twelve players on
// screen does it for thousands of bones a frame.
//
// Sums and products are the ones of the plain formulas, in their order. Sines, cosines
// and angles are within two units of a double's last place, so what comes out as a float
// is the same as with the math library (make test-bone-math).
//
// The polynomials are those of FreeBSD's msun:
// Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
// Developed at SunPro, a Sun Microsystems, Inc. business.
// Permission to use, copy, modify, and distribute this software is freely granted,
// provided that this notice is preserved.
#pragma once
#include <emmintrin.h>
#include <math.h>
#include <string.h>

// Calls between bones would keep the processor from working on several at once: 28 ns
// a bone instead of 8.
#define BONE_INLINE static inline __attribute__((always_inline))

#define MULTIPLY_ADD(r, z, c) _mm_add_pd(_mm_mul_pd(r, z), _mm_set1_pd(c))

// Of angles from 0 to a quarter turn: the first ten terms of the series
BONE_INLINE __m128d quarter_sines(__m128d x)
{
	const __m128d z = _mm_mul_pd(x, x);
	__m128d r = _mm_set1_pd(-1 / 121645100408832000.);
	r = MULTIPLY_ADD(r, z, 1 / 355687428096000.);
	r = MULTIPLY_ADD(r, z, -1 / 1307674368000.);
	r = MULTIPLY_ADD(r, z, 1 / 6227020800.);
	r = MULTIPLY_ADD(r, z, -1 / 39916800.);
	r = MULTIPLY_ADD(r, z, 1 / 362880.);
	r = MULTIPLY_ADD(r, z, -1 / 5040.);
	r = MULTIPLY_ADD(r, z, 1 / 120.);
	r = MULTIPLY_ADD(r, z, -1 / 6.);
	return _mm_add_pd(x, _mm_mul_pd(_mm_mul_pd(x, z), r));
}

// Of angles up to a few hundred
BONE_INLINE void sines_and_cosines(__m128d x, __m128d *sines, __m128d *cosines)
{
	const __m128i quarters = _mm_cvtpd_epi32(_mm_mul_pd(x, _mm_set1_pd(6.36619772367581382433e-01)));
	const __m128d k = _mm_cvtepi32_pd(quarters);
	x = _mm_sub_pd(x, _mm_mul_pd(k, _mm_set1_pd(1.57079632673412561417e+00)));
	x = _mm_sub_pd(x, _mm_mul_pd(k, _mm_set1_pd(6.07710050650619224932e-11)));
	const __m128d z = _mm_mul_pd(x, x);
	__m128d s = _mm_set1_pd(1.58969099521155010221e-10), c = _mm_set1_pd(-1.13596475577881948265e-11);
	s = MULTIPLY_ADD(s, z, -2.50507602534068634195e-08), c = MULTIPLY_ADD(c, z, 2.08757232129817482790e-09);
	s = MULTIPLY_ADD(s, z, 2.75573137070700676789e-06), c = MULTIPLY_ADD(c, z, -2.75573143513906633035e-07);
	s = MULTIPLY_ADD(s, z, -1.98412698298579493134e-04), c = MULTIPLY_ADD(c, z, 2.48015872894767294178e-05);
	s = MULTIPLY_ADD(s, z, 8.33333333332248946124e-03), c = MULTIPLY_ADD(c, z, -1.38888888888741095749e-03);
	s = MULTIPLY_ADD(s, z, -1.66666666666666324348e-01), c = MULTIPLY_ADD(c, z, 4.16666666666666019037e-02);
	s = _mm_add_pd(x, _mm_mul_pd(_mm_mul_pd(x, z), s));
	s = _mm_or_pd(s, _mm_and_pd(x, _mm_set1_pd(-0.0)));	// -0 stays what it is
	c = _mm_add_pd(_mm_sub_pd(_mm_set1_pd(1), _mm_mul_pd(_mm_set1_pd(.5), z)), _mm_mul_pd(_mm_mul_pd(z, z), c));
	// Each quarter turn makes a sine the cosine and a cosine the sine turned around
	const __m128i q = _mm_unpacklo_epi32(quarters, quarters), one = _mm_set1_epi32(1);
	const __m128d swap = _mm_castsi128_pd(_mm_cmpeq_epi32(_mm_and_si128(q, one), one));
	const __m128d below = _mm_castsi128_pd(_mm_slli_epi64(_mm_srli_epi64(q, 1), 63));
	const __m128d left = _mm_castsi128_pd(_mm_slli_epi64(_mm_srli_epi64(_mm_add_epi32(q, one), 1), 63));
	*sines = _mm_xor_pd(_mm_or_pd(_mm_and_pd(swap, c), _mm_andnot_pd(swap, s)), below);
	*cosines = _mm_xor_pd(_mm_or_pd(_mm_and_pd(swap, s), _mm_andnot_pd(swap, c)), left);
}

// asin(x) = x + x * asin_rest(x * x), for x up to a half
BONE_INLINE double asin_rest(double z)
{
	const double p = z * (1.66666666666666657415e-01 + z * (-3.25565818622400915405e-01 + z * (2.01212532134862925881e-01 +
		z * (-4.00555345006794114027e-02 + z * (7.91534994289814532176e-04 + z * 3.47933107596021167570e-05)))));
	const double q = 1 + z * (-2.40339491173441421878e+00 + z * (2.02094576023350569471e+00 +
		z * (-6.88283971605453293030e-01 + z * 7.70381505559019352791e-02)));
	return p / q;
}
// acos, for cosines from 0 to 1
BONE_INLINE double quarter_angle(double cosine)
{
	if (cosine < .5) return 1.57079632679489655800e+00 - (cosine - (6.12323399573676603587e-17 - cosine * asin_rest(cosine * cosine)));
	const double z = (1 - cosine) * .5, s = __builtin_sqrt(z);
	return 2 * (s + s * asin_rest(z));
}

BONE_INLINE __m128d low_doubles(__m128 v) { return _mm_cvtps_pd(v); }
BONE_INLINE __m128d high_doubles(__m128 v) { return _mm_cvtps_pd(_mm_movehl_ps(v, v)); }
BONE_INLINE __m128 to_floats(__m128d low, __m128d high) { return _mm_movelh_ps(_mm_cvtpd_ps(low), _mm_cvtpd_ps(high)); }

// ---- quaternions ------------------------------------------------------------

// Of three angles; s and c have room for a fourth
BONE_INLINE void three_sines_and_cosines(const double *angles, double *s, double *c)
{
	if (fabs(angles[0]) < 256 && fabs(angles[1]) < 256 && fabs(angles[2]) < 256) {
		__m128d sines, cosines;
		sines_and_cosines(_mm_loadu_pd(angles), &sines, &cosines);
		_mm_storeu_pd(s, sines), _mm_storeu_pd(c, cosines);
		sines_and_cosines(_mm_set1_pd(angles[2]), &sines, &cosines);
		_mm_storeu_pd(s + 2, sines), _mm_storeu_pd(c + 2, cosines);
	} else {
		for (int i = 0; i < 3; i++) s[i] = sin(angles[i]), c[i] = cos(angles[i]);
	}
}

BONE_INLINE void angle_quaternion_math(const float *angles, float *quaternion)
{
	double s[4], c[4];
	three_sines_and_cosines((double[]){ angles[0] * 0.5, angles[1] * 0.5, angles[2] * 0.5 }, s, c);
	const double sr = s[0], sp = s[1], sy = s[2], cr = c[0], cp = c[1], cy = c[2];
	quaternion[0] = (float)(sr * cp * cy - cr * sp * sy);
	quaternion[1] = (float)(cr * sp * cy + sr * cp * sy);
	quaternion[2] = (float)(cr * cp * sy - sr * sp * cy);
	quaternion[3] = (float)(cr * cp * cy + sr * sp * sy);
}

// QuaternionSlerp's work comes in two parts: what the two poses alone decide,
struct turn { double omega, sinom; enum { SINES, STRAIGHT, OPPOSITE } kind; };
BONE_INLINE struct turn turn_between(const float *p, float *q)	// flips q when needed
{
	const __m128 pf = _mm_loadu_ps(p), qf = _mm_loadu_ps(q);
	const __m128d p01 = low_doubles(pf), p23 = high_doubles(pf);
	__m128d q01 = low_doubles(qf), q23 = high_doubles(qf);
	const __m128d d01 = _mm_sub_pd(p01, q01), d23 = _mm_sub_pd(p23, q23), s01 = _mm_add_pd(p01, q01), s23 = _mm_add_pd(p23, q23);
	double d[4], s[4], c[4];
	_mm_storeu_pd(d, _mm_mul_pd(d01, d01)), _mm_storeu_pd(d + 2, _mm_mul_pd(d23, d23));
	_mm_storeu_pd(s, _mm_mul_pd(s01, s01)), _mm_storeu_pd(s + 2, _mm_mul_pd(s23, s23));
	// The game stores the second sum as a float before its last part, which decides
	// the direction when the poses are half a turn apart.
	if (d[0] + d[1] + d[2] + d[3] > (float)(s[0] + s[1] + s[2]) + s[3]) {
		_mm_storeu_ps(q, _mm_xor_ps(qf, _mm_set1_ps(-0.0f)));
		q01 = _mm_xor_pd(q01, _mm_set1_pd(-0.0)), q23 = _mm_xor_pd(q23, _mm_set1_pd(-0.0));
	}
	_mm_storeu_pd(c, _mm_mul_pd(p01, q01)), _mm_storeu_pd(c + 2, _mm_mul_pd(p23, q23));
	const double cosom = c[0] + c[1] + c[2] + c[3];
	if (!(1.0 + cosom > 0.00000001)) return (struct turn){ .kind = OPPOSITE };
	if (!(1.0 - cosom > 0.00000001)) return (struct turn){ .kind = STRAIGHT };
	if (cosom >= 0) return (struct turn){ quarter_angle(cosom), __builtin_sqrt((1 - cosom) * (1 + cosom)), SINES };
	const double omega = acos(cosom);	// only by what rounding adds to a quarter turn
	return (struct turn){ omega, sin(omega), SINES };
}
// and how far from one to the other.
BONE_INLINE void turn_by(const struct turn *turn, const float *p, const float *q, float t, float *qt)
{
	if (turn->kind == OPPOSITE) {
		float r[4] = { -q[1], q[0], -q[3], q[2] };
		double sclp = sin((1.0 - t) * (0.5 * M_PI)), sclq = sin(t * (0.5 * M_PI));
		for (int i = 0; i < 3; i++) qt[i] = (float)(sclp * p[i] + sclq * r[i]);
		qt[3] = r[3];
		return;
	}
	__m128d scale = _mm_set_pd(t, 1.0 - t);
	if (turn->kind == SINES) {
		const __m128d angles = _mm_mul_pd(scale, _mm_set1_pd(turn->omega));
		if (t >= 0 && t <= 1) scale = quarter_sines(angles);
		else scale = _mm_set_pd(sin(t * turn->omega), sin((1.0 - t) * turn->omega));
		scale = _mm_div_pd(scale, _mm_set1_pd(turn->sinom));
	}
	const __m128d sclp = _mm_unpacklo_pd(scale, scale), sclq = _mm_unpackhi_pd(scale, scale);
	const __m128 pf = _mm_loadu_ps(p), qf = _mm_loadu_ps(q);
	_mm_storeu_ps(qt, to_floats(_mm_add_pd(_mm_mul_pd(sclp, low_doubles(pf)), _mm_mul_pd(sclq, low_doubles(qf))),
	                            _mm_add_pd(_mm_mul_pd(sclp, high_doubles(pf)), _mm_mul_pd(sclq, high_doubles(qf)))));
}

// a = by * a + with * b
__attribute__((unused)) static void blend(float *a, float by, const float *b, float with, unsigned n)
{
	const __m128d x = _mm_set1_pd(by), y = _mm_set1_pd(with);
	unsigned i = 0;
	for (; i + 4 <= n; i += 4) {
		const __m128 af = _mm_loadu_ps(a + i), bf = _mm_loadu_ps(b + i);
		_mm_storeu_ps(a + i, to_floats(_mm_add_pd(_mm_mul_pd(x, low_doubles(af)), _mm_mul_pd(y, low_doubles(bf))),
		                               _mm_add_pd(_mm_mul_pd(x, high_doubles(af)), _mm_mul_pd(y, high_doubles(bf)))));
	}
	for (; i < n; i++) a[i] = (float)((double)by * a[i] + (double)with * b[i]);
}

// ---- matrices ---------------------------------------------------------------

BONE_INLINE void quaternion_matrix_math(const float *q, float (*m)[4])	// leaves the last column
{
	const double x = q[0], y = q[1], z = q[2], w = q[3];
	const double xx = 2 * x * x, xy = 2 * x * y, xz = 2 * x * z, yy = 2 * y * y, yz = 2 * y * z, zz = 2 * z * z;
	const double wx = 2 * w * x, wy = 2 * w * y, wz = 2 * w * z;
	m[0][0] = (float)(1.0 - yy - zz), m[0][1] = (float)(xy - wz), m[0][2] = (float)(xz + wy);
	m[1][0] = (float)(xy + wz), m[1][1] = (float)(1.0 - xx - zz), m[1][2] = (float)(yz - wx);
	m[2][0] = (float)(xz - wy), m[2][1] = (float)(yz + wx), m[2][2] = (float)(1.0 - xx - yy);
}

__attribute__((unused)) static void angle_matrix_math(const float *angles, float (*m)[4])	// degrees
{
	const double k = M_PI * 2 / 360;
	double s[4], c[4];
	three_sines_and_cosines((double[]){ angles[0] * k, angles[1] * k, angles[2] * k }, s, c);
	const double sp = s[0], sy = s[1], sr = s[2], cp = c[0], cy = c[1], cr = c[2];
	m[0][0] = (float)(cp * cy);
	m[1][0] = (float)(cp * sy);
	m[2][0] = (float)-sp;
	m[0][1] = (float)(sr * sp * cy + cr * -sy);
	m[1][1] = (float)(sr * sp * sy + cr * cy);
	m[2][1] = (float)(sr * cp);
	m[0][2] = (float)(cr * sp * cy + -sr * -sy);
	m[1][2] = (float)(cr * sp * sy + -sr * cy);
	m[2][2] = (float)(cr * cp);
	m[0][3] = 0; m[1][3] = 0; m[2][3] = 0;
}

struct wide_matrix { __m128d low[3], high[3]; };
BONE_INLINE struct wide_matrix widen(const float (*m)[4])
{
	struct wide_matrix wide = {0};
	for (int i = 0; i < 3; i++) {
		const __m128 row = _mm_loadu_ps(m[i]);
		wide.low[i] = low_doubles(row), wide.high[i] = high_doubles(row);
	}
	return wide;
}
BONE_INLINE void concat_math(const float (*a)[4], const struct wide_matrix *b, float (*out)[4])	// out may be a
{
	for (int i = 0; i < 3; i++) {
		const __m128d x = _mm_set1_pd(a[i][0]), y = _mm_set1_pd(a[i][1]), z = _mm_set1_pd(a[i][2]);
		const __m128d low = _mm_add_pd(_mm_add_pd(_mm_mul_pd(x, b->low[0]), _mm_mul_pd(y, b->low[1])), _mm_mul_pd(z, b->low[2]));
		const __m128d high = _mm_add_pd(_mm_add_pd(_mm_mul_pd(x, b->high[0]), _mm_mul_pd(y, b->high[1])), _mm_mul_pd(z, b->high[2]));
		_mm_storeu_ps(out[i], to_floats(low, _mm_add_pd(high, _mm_set_pd(a[i][3], -0.0))));	// -0 changes nothing
	}
}
#undef MULTIPLY_ADD
