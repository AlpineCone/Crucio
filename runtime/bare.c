
// What programs without an operating system need as well. The C library has
// these on all others. This follows windows.c in the same file.
typedef __SIZE_TYPE__ Size;

void* memcpy(void* restrict to, const void* restrict from, Size count) {
    unsigned char* target = to;
    const unsigned char* source = from;
    for (Size i = 0; i < count; ++i) {
        target[i] = source[i];
    }
    return to;
}
void* memmove(void* to, const void* from, Size count) {
    unsigned char* target = to;
    const unsigned char* source = from;
    if ((Size)target - (Size)source >= count) {
        for (Size i = 0; i < count; ++i) {
            target[i] = source[i];
        }
    } else {
        for (Size i = count; i > 0; --i) {
            target[i - 1] = source[i - 1];
        }
    }
    return to;
}
void* memset(void* to, int value, Size count) {
    unsigned char* target = to;
    for (Size i = 0; i < count; ++i) {
        target[i] = (unsigned char)value;
    }
    return to;
}
int memcmp(const void* left, const void* right, Size count) {
    const unsigned char* a = left;
    const unsigned char* b = right;
    for (Size i = 0; i < count; ++i) {
        if (a[i] != b[i]) {
            return a[i] - b[i];
        }
    }
    return 0;
}
int bcmp(const void* left, const void* right, Size count) { return memcmp(left, right, count); }

/// The remainder of a division, with the sign of `x`.
double fmod(double x, double y) {
    const UInt64 all = BITS(double, UInt64, x);
    const UInt64 sign = all & 1ull << 63;
    UInt64 a = all ^ sign;
    UInt64 b = BITS(double, UInt64, y) & ~(1ull << 63);
    const UInt64 infinity = 0x7ffull << 52;
    if (a >= infinity || b > infinity || b == 0) {
        return (x * y) / (x * y);
    }
    if (a < b) {
        return x;
    }
    // Both as whole numbers of 53 bits, times a power of two.
    int exponentA = (int)(a >> 52);
    int exponentB = (int)(b >> 52);
    const UInt64 digits = (1ull << 52) - 1;
    a = exponentA != 0 ? (a & digits) | 1ull << 52 : a;
    b = exponentB != 0 ? (b & digits) | 1ull << 52 : b;
    exponentA += exponentA == 0;
    exponentB += exponentB == 0;
    a %= b;
    for (; exponentA > exponentB && a != 0; --exponentA) {
        a = (a << 1) % b;
    }
    if (a == 0) {
        return doubleOf(sign);
    }
    while (a >> 52 == 0 && exponentB > 1) {
        a <<= 1;
        --exponentB;
    }
    return doubleOf(sign | (a >> 52 == 0 ? a : (a & digits) | (UInt64)exponentB << 52));
}
float fmodf(float x, float y) { return (float)fmod(x, y); }

double trunc(double x) {
    const UInt64 bits = BITS(double, UInt64, x);
    const int exponent = (int)(bits >> 52 & 0x7ff) - 1023;
    if (exponent >= 52) {
        return x;
    }
    return doubleOf(bits & (exponent < 0 ? 1ull << 63 : ~0ull << (52 - exponent)));
}
double floor(double x) {
    const double whole = trunc(x);
    return whole > x ? whole - 1 : whole;
}
double ceil(double x) {
    const double whole = trunc(x);
    return whole < x ? whole + 1 : whole;
}
double round(double x) {
    const double whole = trunc(x);
    const double rest = x - whole;
    return rest >= 0.5 ? whole + 1 : rest <= -0.5 ? whole - 1 : whole;
}
float truncf(float x) { return (float)trunc(x); }
float floorf(float x) { return (float)floor(x); }
float ceilf(float x) { return (float)ceil(x); }
float roundf(float x) { return (float)round(x); }
