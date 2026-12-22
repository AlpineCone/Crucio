// Compares `runtime/windows.c` with what the C compiler of this system brings.
#include <math.h>
#include <stdio.h>
#include <string.h>

#define __udivti3 ownUdiv
#define __umodti3 ownUmod
#define __divti3 ownDiv
#define __modti3 ownMod
#define __floatuntidf ownFloatuntidf
#define __floatuntisf ownFloatuntisf
#define __floattidf ownFloattidf
#define __floattisf ownFloattisf
#define __fixunsdfti ownFixunsdfti
#define __fixunssfti ownFixunssfti
#define __fixdfti ownFixdfti
#define __fixsfti ownFixsfti
#define __extendhfsf2 ownExtend
#define __truncdfhf2 ownTruncate
#define __truncsfhf2 ownTruncateFloat
#include "../../runtime/windows.c"

static UInt64 state = 88172645463325252ull;
static UInt64 next(void) {
    state ^= state << 13;
    state ^= state >> 7;
    return state ^= state << 17;
}
/// A number with any count of bits, and often long rows of equal bits.
static UInt128 number(void) {
    UInt128 x = (UInt128)next() << 64 | next();
    if (next() % 4 == 0) {
        x = ((UInt128)1 << next() % 128) - next() % 3;
    } else if (next() % 4 == 0) {
        x |= ~(UInt128)0 << next() % 128;
    }
    return x >> next() % 128;
}

static int failures = 0;
#define CHECK(condition)                                                                                               \
    if (!(condition) && ++failures < 20) {                                                                             \
        printf("line %d, round %d: %s\n", __LINE__, i, #condition);                                                    \
    }

static int isSame(float a, float b) { return isnan(a) ? isnan(b) : memcmp(&a, &b, sizeof(a)) == 0; }

int main(void) {
    for (int i = 0; i < 1000000; ++i) {
        const UInt128 a = number(), b = number();
        const Int128 c = next() % 2 ? -a : a, d = next() % 2 ? -b : b;
        if (b != 0) {
            CHECK(ownUdiv(a, b) == a / b);
            CHECK(ownUmod(a, b) == a % b);
            if (d != -1) {
                CHECK(ownDiv(c, d) == c / d);
                CHECK(ownMod(c, d) == c % d);
            }
        }
        CHECK(ownFloatuntidf(a) == (double)a);
        CHECK(ownFloatuntisf(a) == (float)a);
        CHECK(ownFloattidf(c) == (double)c);
        CHECK(ownFloattisf(c) == (float)c);
        const double real = (double)(a >> 1) / (double)(1 + next() % 5);
        CHECK(ownFixunsdfti(real) == (UInt128)real);
        CHECK(ownFixunssfti((float)(a >> 2)) == (UInt128)(float)(a >> 2));
        CHECK(ownFixdfti(-real / 2) == (Int128)(-real / 2));
        CHECK(ownFixsfti((float)(c / 4)) == (Int128)(float)(c / 4));
        double wide = ldexp((double)(next() >> 11), (int)(next() % 48) - 82);
        wide = next() % 2 ? wide : -wide;
        if (next() % 4 == 0) { // Right between two values, or next to that.
            wide = nextafter((double)BITS(unsigned short, _Float16, (unsigned short)(next() & 0x7bff)) + 0x1p-25, (double)(next() % 3) * 1e5);
        }
        CHECK(isSame((float)ownTruncate(wide), (float)(_Float16)wide));
        CHECK(isSame((float)ownTruncateFloat((float)wide), (float)(_Float16)(float)wide));
    }
    for (int i = 0; i < 65536; ++i) {
        const _Float16 half = BITS(unsigned short, _Float16, (unsigned short)i);
        CHECK(isSame(ownExtend(half), (float)half));
        CHECK(isSame((float)ownTruncate((double)half), (float)half));
    }
    printf("%d wrong\n", failures);
    return failures != 0;
}
