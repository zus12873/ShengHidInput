// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SHENG_PEN_MOTION_H
#define SHENG_PEN_MOTION_H
#include <stdint.h>
#include "PenMotionSettings.h"

namespace penMotion {
// Integer One Euro filter in normalized HID coordinates. No floating point in
// the kernel. Time is measured, not inferred from the panel's nominal rate.
constexpr unsigned defaults = PEN_MOTION_DEFAULT;
inline bool valid(unsigned options) {
    return pen_motion_valid(options);
}
inline int64_t alpha(unsigned cutoffMilliHz, uint64_t dtUs) {
    const uint64_t w = 6283ull * cutoffMilliHz * dtUs;
    return int64_t(w * 65536 / (1000000000000ull + w));
}
struct Axis {
    int raw=0;
    int64_t position=0, velocity=0;
    void reset(int value) { raw=value;position=int64_t(value)*65536;velocity=0; }
    int update(int value,uint64_t dtUs,unsigned strength) {
        const int64_t speed=int64_t(value-raw)*1000000/int64_t(dtUs);
        velocity+=alpha(1000,dtUs)*(speed-velocity)/65536;
        raw=value;
        const uint64_t magnitude=uint64_t(velocity<0?-velocity:velocity);
        const unsigned base=strength==1?12000:strength==2?6000:3000;
        const unsigned cutoff=base+unsigned(magnitude>100000?200000:magnitude*2);
        position+=alpha(cutoff,dtUs)*(int64_t(value)*65536-position)/65536;
        return int((position+32768)/65536);
    }
};
struct Filter {
    Axis x,y;
    uint64_t lastUs=0;
    unsigned previous=~0u;
    void reset() {lastUs=0;previous=~0u;}
    void update(int &px,int &py,uint64_t nowUs,unsigned strength,bool range) {
        if(!range) {reset();return;}
        if(!lastUs || nowUs<=lastUs || nowUs-lastUs>100000 || strength!=previous || !strength) {
            x.reset(px);y.reset(py);
        } else {
            const uint64_t dt=nowUs-lastUs;
            px=x.update(px,dt,strength);py=y.update(py,dt,strength);
        }
        lastUs=nowUs;previous=strength;
    }
};
struct Scroll {
    bool active=false;
    int anchor=0;
    int64_t remainder=0;
    uint64_t lastUs=0;
    unsigned previous=0;
    void reset() {active=false;remainder=0;lastUs=0;}
    int update(int y,uint64_t nowUs,bool enabled,unsigned options) {
        if(!enabled) {reset();return 0;}
        if(!active || nowUs<=lastUs || nowUs-lastUs>100000 || options!=previous) {
            active=true;anchor=y;remainder=0;lastUs=nowUs;previous=options;return 0;
        }
        lastUs=nowUs;
        // Spatial hysteresis preserves slow movement while rejecting small
        // reversals. It does not discard every sub-threshold frame delta.
        const int offset=anchor-y;
        const int deadband=48;
        const int delta=offset>deadband?offset-deadband:offset< -deadband?offset+deadband:0;
        anchor-=delta;
        remainder+=int64_t(delta)*pen_motion_gain(options)*((options&32768u)?-1:1);
        int wheel=int(remainder/2560000);
        remainder-=int64_t(wheel)*2560000;
        // Discard excess on a coordinate discontinuity; never queue a burst.
        if(wheel>2)wheel=2;if(wheel< -2)wheel=-2;
        return wheel;
    }
};
}
#endif
