// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SHENG_PEN_MOTION_SETTINGS_H
#define SHENG_PEN_MOTION_SETTINGS_H
#include <stdint.h>
// Versioned packed preference:
//   bits  0..12: speed in hundredths (0..5000)
//   bits 13..14: stabilization (0..3)
//   bit  15:     reverse scroll direction (0..1)
//   bit  16:     PEN_MOTION_V2 marker
//   V2 layout (bit 29 == 0):
//     bits 17..18: key A (0..2), bits 19..20: key B (0..2)
//   V3 layout (bit 29 == 1):
//     bits 17..20: key A (0..12)
//     bits 21..24: key B (0..12)
//     bits 25..28: focus key (0..12)
#define PEN_MOTION_V2 65536u
#define PEN_MOTION_V3 (1u << 29)
#define PEN_KEY_SCROLL       0u
#define PEN_KEY_NATIVE       1u
#define PEN_KEY_DISABLED     2u
#define PEN_KEY_RIGHT_CLICK  3u
#define PEN_KEY_MIDDLE_CLICK 4u
#define PEN_KEY_SCREENSHOT   5u
#define PEN_KEY_UNDO         6u
#define PEN_KEY_REDO         7u
#define PEN_KEY_COPY         8u
#define PEN_KEY_PASTE        9u
#define PEN_KEY_SPOTLIGHT    10u
#define PEN_KEY_ERASER       11u
#define PEN_KEY_BRUSH        12u
#define PEN_KEY_MODE_COUNT   13u

#define PEN_MOTION_DEFAULT (PEN_MOTION_V2 | (2u << 13) | (1u << 19) | 1000u)
#define PEN_MOTION_DEFAULT_V3 (PEN_MOTION_V2 | PEN_MOTION_V3 | (2u << 13) | (PEN_KEY_SCROLL << 17) | (PEN_KEY_NATIVE << 21) | (PEN_KEY_SPOTLIGHT << 25) | 1000u)

static inline unsigned pen_motion_pack_v3(unsigned units, unsigned stabilization, unsigned reverse,
                                          unsigned keyA, unsigned keyB, unsigned keyFocus) {
    return PEN_MOTION_V2 | PEN_MOTION_V3 | (units & 8191u) | ((stabilization & 3u) << 13) |
           ((reverse & 1u) << 15) | ((keyA & 15u) << 17) | ((keyB & 15u) << 21) | ((keyFocus & 15u) << 25);
}

static inline unsigned pen_motion_key_mode(unsigned options, unsigned key) {
    if (options & PEN_MOTION_V3) {
        return key < 3u ? ((options >> (17u + key * 4u)) & 15u) : PEN_KEY_DISABLED;
    }
    return key < 2u ? ((options >> (17u + key * 2u)) & 3u) : PEN_KEY_NATIVE;
}

static inline int pen_motion_valid(unsigned value) {
    if (!(value & PEN_MOTION_V2) || (value & 8191u) > 5000u) return 0;
    if (value & PEN_MOTION_V3) {
        return !(value & ~((1u << 30) - 1u)) &&
               pen_motion_key_mode(value, 0) < PEN_KEY_MODE_COUNT &&
               pen_motion_key_mode(value, 1) < PEN_KEY_MODE_COUNT &&
               pen_motion_key_mode(value, 2) < PEN_KEY_MODE_COUNT;
    }
    return !(value & ~2097151u) && pen_motion_key_mode(value, 0) < 3u && pen_motion_key_mode(value, 1) < 3u;
}

static inline unsigned pen_motion_legacy(unsigned value) {
    if (value & ~1023u || (value & 255u) < 25u || (value & 255u) > 200u) return 0;
    unsigned speed = (value & 255u) * 100u;
    return PEN_MOTION_V2 | (1u << 19) | (value >> 8 << 13) | (speed > 5000u ? 5000u : speed);
}

// A nonzero speed must emit within the finite 32767-unit panel travel. Native
// Wheel reports are integral, so the curve starts at about 1% of the old gain.
static inline unsigned pen_motion_gain(unsigned options) {
    unsigned units = options & 8191u;
    return units ? 100u + (units * 4900u + 2500u) / 5000u : 0;
}

// Half the slider travel is reserved for 0..1%; the other half covers 1..50%.
static inline unsigned pen_motion_slider_units(double position) {
    if (position < 0) position = 0;
    if (position > 1000) position = 1000;
    return (unsigned)(position <= 500 ? position / 5.0 + 0.5 : 100 + (position - 500) * 9.8 + 0.5);
}

static inline double pen_motion_slider_position(unsigned units) {
    return units <= 100 ? units * 5.0 : 500 + (units - 100) / 9.8;
}
#endif
