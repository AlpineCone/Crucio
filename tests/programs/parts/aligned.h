// A struct with a higher alignment than any type has by itself.
#if defined(_MSC_VER)
struct __declspec(align(64)) Wide { int a; unsigned char b; };
#else
struct Wide { int a; unsigned char b; } __attribute__((aligned(64)));
#endif
struct HasWide { unsigned char a; struct Wide wide; unsigned char last; };
static inline int isRight(const struct HasWide *p) {
    return p->a == 1 && p->wide.a == 2 && p->wide.b == 3 && p->last == 4 && sizeof *p == 192 && (unsigned long long)p % 64 == 0;
}
