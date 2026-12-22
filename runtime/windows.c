// Functions that LLVM calls for numbers that the processor cannot handle by
// itself. Other systems have them in a library of the C compiler, and Windows
// has none, so the compiler adds this file to every program for Windows.
typedef __int128 Int128;
typedef unsigned __int128 UInt128;
typedef unsigned long long UInt64;

/// The bits of a value as another type.
#define BITS(From, To, value) (((union { From from; To to; }){.from = (value)}).to)

static inline UInt64 high(UInt128 x) { return (UInt64)(x >> 64); }

/// Divides a number of two 64-bit digits by one digit. The top digit must be
/// less than the divisor, so that the result has one digit.
static UInt64 divideDigits(UInt64 top, UInt64 bottom, UInt64 divisor, UInt64* rest) {
    // Long division with 32-bit digits, after Knuth. The guess for each digit
    // is at most two too large if the highest bit of the divisor is set.
    const int shift = __builtin_clzll(divisor);
    const UInt64 half = 1ull << 32;
    divisor <<= shift;
    const UInt64 divisorTop = divisor >> 32;
    const UInt64 divisorBottom = divisor & (half - 1);
    if (shift != 0) {
        top = top << shift | bottom >> (64 - shift);
        bottom <<= shift;
    }
    UInt64 result = 0;
    for (int i = 32; i >= 0; i -= 32) {
        const UInt64 next = bottom >> i & (half - 1);
        UInt64 guess = top / divisorTop;
        UInt64 left = top % divisorTop;
        while (guess >= half || guess * divisorBottom > (left << 32 | next)) {
            --guess;
            left += divisorTop;
            if (left >= half) {
                break;
            }
        }
        top = (top << 32 | next) - guess * divisor; // Wraps to the right result.
        result = result << 32 | guess;
    }
    *rest = top >> shift;
    return result;
}

static UInt128 divide(UInt128 a, UInt128 b, UInt128* rest) {
    if (high(b) == 0) {
        const UInt64 divisor = (UInt64)b;
        const UInt64 top = high(a) / divisor;
        UInt64 left = high(a) % divisor;
        const UInt64 bottom = divideDigits(left, (UInt64)a, divisor, &left);
        *rest = left;
        return (UInt128)top << 64 | bottom;
    }
    // The result has one digit. Dividing by the top digit of `b` alone gives
    // that digit or one more, and starting one lower makes it one less.
    const int shift = __builtin_clzll(high(b));
    UInt64 left;
    const UInt128 guess = divideDigits(high(a >> 1), (UInt64)(a >> 1), high(b << shift), &left);
    UInt64 result = (UInt64)(guess << shift >> 63);
    if (result != 0) {
        --result;
    }
    a -= result * b;
    if (a >= b) {
        ++result;
        a -= b;
    }
    *rest = a;
    return result;
}

static inline UInt128 absolute(Int128 x) { return x < 0 ? -(UInt128)x : (UInt128)x; }

UInt128 __udivti3(UInt128 a, UInt128 b) {
    UInt128 rest;
    return divide(a, b, &rest);
}
UInt128 __umodti3(UInt128 a, UInt128 b) {
    UInt128 rest;
    divide(a, b, &rest);
    return rest;
}
Int128 __divti3(Int128 a, Int128 b) {
    UInt128 rest;
    const UInt128 result = divide(absolute(a), absolute(b), &rest);
    return (a < 0) != (b < 0) ? -result : result;
}
Int128 __modti3(Int128 a, Int128 b) {
    UInt128 rest;
    divide(absolute(a), absolute(b), &rest);
    return a < 0 ? -rest : rest;
}

/// Rounds to the nearest number with `digits` digits after the first, to an
/// even one if two are as near, and puts it together with its exponent.
static inline UInt64 toReal(UInt128 x, int digits, int bias) {
    if (x == 0) {
        return 0;
    }
    const int zeros = high(x) != 0 ? __builtin_clzll(high(x)) : 64 + __builtin_clzll((UInt64)x);
    x <<= zeros;
    const int dropped = 127 - digits;
    const UInt64 kept = (UInt64)(x >> dropped);
    const UInt128 rest = x << (128 - dropped);
    const UInt128 middle = (UInt128)1 << 127;
    // The first digit adds one to the exponent, and so can rounding up.
    const UInt64 result = ((UInt64)(126 - zeros + bias) << digits) + kept;
    return result + (rest > middle || (rest == middle && kept % 2 != 0));
}

static inline double doubleOf(UInt64 bits) { return BITS(UInt64, double, bits); }
static inline float floatOf(UInt64 bits) { return BITS(unsigned, float, (unsigned)bits); }

double __floatuntidf(UInt128 x) { return doubleOf(toReal(x, 52, 1023)); }
float __floatuntisf(UInt128 x) { return floatOf(toReal(x, 23, 127)); }
double __floattidf(Int128 x) { return doubleOf(toReal(absolute(x), 52, 1023) | (UInt64)(x < 0) << 63); }
float __floattisf(Int128 x) { return floatOf(toReal(absolute(x), 23, 127) | (UInt64)(x < 0) << 31); }

/// The part before the point, without the sign. The result means nothing if it
/// does not fit.
static inline UInt128 toWhole(double x) {
    const UInt64 bits = BITS(double, UInt64, x);
    const int exponent = (int)(bits >> 52 & 0x7ff) - 1023;
    const UInt64 digits = (bits & ((1ull << 52) - 1)) | 1ull << 52;
    if (exponent < 0) {
        return 0;
    }
    return exponent < 52 ? digits >> (52 - exponent) : (UInt128)digits << ((exponent - 52) & 127);
}

UInt128 __fixunsdfti(double x) { return toWhole(x); }
UInt128 __fixunssfti(float x) { return toWhole(x); }
Int128 __fixdfti(double x) { return x < 0 ? -toWhole(x) : toWhole(x); }
Int128 __fixsfti(float x) { return x < 0 ? -toWhole(x) : toWhole(x); }

float __extendhfsf2(_Float16 x) {
    const unsigned bits = BITS(_Float16, unsigned short, x);
    const unsigned sign = (bits & 0x8000) << 16;
    const unsigned exponent = bits >> 10 & 31;
    const unsigned digits = bits & 0x3ff;
    if (exponent == 0) {
        const float small = (float)(int)digits * 0x1p-24f;
        return sign != 0 ? -small : small;
    }
    // Infinity and NaN have the largest exponent in both. A NaN becomes quiet.
    const unsigned wide = exponent == 31 ? 255 : exponent + 127 - 15;
    const unsigned quiet = exponent == 31 && digits != 0 ? 1u << 22 : 0;
    return floatOf(sign | wide << 23 | digits << 13 | quiet);
}

_Float16 __truncdfhf2(double x) {
    const UInt64 all = BITS(double, UInt64, x);
    const unsigned short sign = (unsigned short)(all >> 48 & 0x8000);
    const UInt64 bits = all & ~(1ull << 63);
    unsigned short result;
    if (bits > 0x7ffull << 52) {
        result = (unsigned short)(0x7e00 | (bits >> 42 & 0x3ff)); // NaN
    } else if (bits >= (UInt64)(1023 + 16) << 52) {
        result = 0x7c00; // Infinity
    } else if (bits < (UInt64)(1023 - 14) << 52) {
        // The last digit of the sum has the value of the smallest float16.
        const double sum = doubleOf(bits) + 0x1p28;
        result = (unsigned short)(BITS(double, UInt64, sum) - BITS(double, UInt64, 0x1p28));
    } else {
        const UInt64 rounded = bits + (1ull << 41) - 1 + (bits >> 42 & 1);
        result = (unsigned short)((rounded >> 42) - ((1023 - 15) << 10));
    }
    return BITS(unsigned short, _Float16, (unsigned short)(result | sign));
}
_Float16 __truncsfhf2(float x) { return __truncdfhf2(x); }
