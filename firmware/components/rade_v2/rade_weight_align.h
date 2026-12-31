/*
  rade_weight_align.h

  Alignment for the neural network weight arrays in the generated
  rade_*_data.c files.

  Copyright (c) 2026 The FreeDV Project

  Redistribution and use in source and binary forms, with or without
  modification, are permitted provided that the following conditions
  are met:

  - Redistributions of source code must retain the above copyright
  notice, this list of conditions and the following disclaimer.

  - Redistributions in binary form must reproduce the above copyright
  notice, this list of conditions and the following disclaimer in the
  documentation and/or other materials provided with the distribution.

  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
  ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
  A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
  OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
  EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
  PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
  PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
  LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
  NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
  SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#ifndef RADE_WEIGHT_ALIGN_H
#define RADE_WEIGHT_ALIGN_H

/*
  The weight arrays are read a block of rows at a time by the dense layer
  kernels, so where each starts relative to a cache line matters: on a
  Cortex-A72 (Raspberry Pi 4/CM4), weights that start half-way into a 64 byte
  line nearly triple the L1 refills and slow the encoder by about 10%.
  Without this, the compiler only aligns them to 16 bytes, so their offset
  within a cache line depends on how much code comes before them in the
  library, and an unrelated change anywhere can speed the network up or slow
  it down by that much.

  Every array in rade_*_data.c is declared with RADE_WEIGHT_ALIGN, and
  rade_weight_align_test checks that they are aligned. The generator doesn't
  know about it: after regenerating a data file, run

      python3 script/align_weights.py src/rade_*_data.c
*/

#define RADE_WEIGHT_ALIGNMENT 64

#if defined(_MSC_VER) && !defined(__clang__)
#define RADE_WEIGHT_ALIGN __declspec(align(RADE_WEIGHT_ALIGNMENT))
#else
#define RADE_WEIGHT_ALIGN __attribute__((aligned(RADE_WEIGHT_ALIGNMENT)))
#endif

#endif /* RADE_WEIGHT_ALIGN_H */
