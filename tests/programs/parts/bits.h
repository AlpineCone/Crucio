#ifndef BITS_H
#define BITS_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t low : 3;
    bool isOn : 1;
    uint32_t : 5;
    int32_t signed_ : 4;
    int64_t wide : 41;
    int32_t after;
} Bits;
typedef struct {
    union {
        struct { uint8_t length : 4; uint8_t version : 4; };
        uint8_t first;
    };
    uint16_t total;
} Packet;
static inline int64_t sumOfBits(Bits bits) { return bits.low + bits.isOn + bits.signed_ + bits.wide + bits.after; }
#endif
