// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// GCC turns sin(x) and cos(x) of the same argument into one call. The OS/2
// target has no sincos(), so GCC calls cexpf(0 + x*i) (cexp, cexpl for double
// and long double) instead. The results it got back from kLIBC were NaN:
// SkPath::arcTo() produced NaN control points, which made every SVG arc
// vanish (e.g. most letters of the Guardian logo). These definitions, built by
// the same compiler as their callers, take precedence over kLIBC's.
//
// They must not call sin() and cos() themselves, or GCC would turn that back
// into a call to cexp*(); the x87 FSINCOS instruction does the work instead.

#include <math.h>

namespace {

// Sine and cosine of `x` with FSINCOS. Arguments outside the instruction's
// range (|x| >= 2^63) are reduced modulo 2*pi first.
inline void X87SinCos(long double x, long double* s, long double* c) {
  long double sine, cosine;
  asm("fsincos\n\t"
      "fnstsw %%ax\n\t"
      "testl $0x400, %%eax\n\t"
      "jz 2f\n\t"
      "fldpi\n\t"
      "fadd %%st(0), %%st\n\t"
      "fxch %%st(1)\n"
      "1:\n\t"
      "fprem1\n\t"
      "fnstsw %%ax\n\t"
      "testl $0x400, %%eax\n\t"
      "jnz 1b\n\t"
      "fstp %%st(1)\n\t"
      "fsincos\n"
      "2:"
      : "=t"(cosine), "=u"(sine)
      : "0"(x)
      : "eax", "cc");
  *s = sine;
  *c = cosine;
}

}  // namespace

extern "C" {

__complex__ float cexpf(__complex__ float z) {
  long double s, c;
  X87SinCos(__imag__ z, &s, &c);
  const float e = expf(__real__ z);
  __complex__ float r;
  __real__ r = static_cast<float>(e * c);
  __imag__ r = static_cast<float>(e * s);
  return r;
}

__complex__ double cexp(__complex__ double z) {
  long double s, c;
  X87SinCos(__imag__ z, &s, &c);
  const double e = exp(__real__ z);
  __complex__ double r;
  __real__ r = static_cast<double>(e * c);
  __imag__ r = static_cast<double>(e * s);
  return r;
}

__complex__ long double cexpl(__complex__ long double z) {
  long double s, c;
  X87SinCos(__imag__ z, &s, &c);
  const long double e = expl(__real__ z);
  __complex__ long double r;
  __real__ r = e * c;
  __imag__ r = e * s;
  return r;
}

}  // extern "C"
