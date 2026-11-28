/*
 * This file is part of the ezDV project (https://github.com/tmiw/ezDV).
 * Copyright (c) 2026 Mooneer Salem
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef RADE_VERIFY_H
#define RADE_VERIFY_H

#include <cstddef>

namespace ezdv
{

namespace audio
{

/**
 * Feature recording for RADE's integration verification procedure
 * (radae's doc/verification): the features at the encoder's input and at
 * the decoder's output, kept in PSRAM and then sent over the console for
 * loss.py (see EZDV_RADE_VERIFY).
 */
namespace RadeVerify
{
    enum Which { TX = 0, RX = 1 };

    // Starts (or restarts) recording one side.
    void Start(Which which);

    // Adds frames (NB_TOTAL_FEATURES floats each). Does nothing unless
    // recording; frames past the buffer's end are counted, not kept.
    void Record(Which which, const float* frames, int numFrames);

    int NumFrames(Which which);

    // Stops recording and prints what was recorded (as whole frames, with
    // only the features loss.py uses kept), in base64, as
    // "FEAT <TX|RX> <line>" ... "FEAT <TX|RX> END <frames>".
    void Dump(Which which);

    // The demodulator's input (8 kHz), from its first call, for reproducing
    // the receiver on a host; printed as "PCM MODEM <line>" ... "PCM MODEM END <samples>".
    void RecordModem(const short* samples, int n);
    void DumpModem();
}

}

}

#endif // RADE_VERIFY_H
