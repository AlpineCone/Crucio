// Things in C headers that need care. Everything here is defined in the header,
// so the tests need no C file.
#ifndef SHAPES_H
#define SHAPES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { int32_t x, y; } Point;
struct Rect { Point origin; float width; double height; };
struct Big { int64_t parts[5]; };
struct Small { unsigned char r, g, b; };
struct __attribute__((packed)) Packed { char kind; int32_t number; int64_t wide; };
struct __attribute__((aligned(16))) Wide { int64_t a, b; int32_t c[3]; };
struct __attribute__((packed)) Crammed { char kind; struct Wide wide; struct Wide more[2]; char end; };
struct Hidden;
typedef struct Hidden Hidden;
struct Node { struct Node* next; const char* name; int32_t type; };

typedef enum { ColorRed = 1, ColorGreen, ColorBlue = 40 } Color;
enum { Loose = 7, Negative = -3 };

typedef union { int32_t type; struct { int32_t type; float x; } motion; int64_t whole; unsigned char bytes[16]; } Event;
struct Tagged { int kind; union { int number; float real; }; struct { short low, high; }; };
struct Flags { unsigned a : 3; unsigned b : 5; int after; };
struct Long { long double value; int number; };

#define LIMIT 100
#define MASK 0xFFFFFFFFu
#define BIG 0x1FFFFFFFFull
#define SCALE (2.5f * 2)
#define TITLE "shapes" " and more"
#define ALIAS LIMIT
#define makePoint pointAt
#define POINT_TYPE Point
#define NOTHING ((void*)0)
#define FAILED ((void*)-1)
#define LETTER 'x'
#define BROKEN {
#define COMMAS 1, 2
#define EMPTY
#define CALL(x) (x)
#define NOT_CONSTANT pointAt(1, 2)
#define SHIFTED (1 << 4 | ColorGreen)

static inline Point pointAt(int32_t x, int32_t y) { Point p = {x, y}; return p; }
static inline int32_t sumPoint(Point p) { return p.x + p.y; }
static inline struct Rect rectOf(Point origin, float w, double h) { struct Rect r = {origin, w, h}; return r; }
static inline double area(struct Rect r) { return r.width * r.height; }
static inline struct Big bigOf(int64_t first) { struct Big b = {{first, 2, 3, 4, 5}}; return b; }
static inline int64_t sumBig(struct Big b, int32_t scale) { int64_t s = 0; for (int i = 0; i < 5; ++i) s += b.parts[i]; return s * scale; }
static inline struct Small smallOf(unsigned char v) { struct Small s = {v, (unsigned char)(v + 1), (unsigned char)(v + 2)}; return s; }
static inline int sumSmall(struct Small s) { return s.r * 100 + s.g * 10 + s.b; }
static inline int64_t readPacked(const struct Packed* p) { return p->kind + p->number + p->wide; }
static inline int32_t eventKind(Event e) { return e.type; }
static inline float eventX(const Event* e) { return e->motion.x; }
static inline int32_t apply(int32_t (*f)(int32_t, void*), int32_t x, void* data) { return f(x, data); }
static inline int32_t doubled(int32_t x, void* data) { (void)data; return x * 2; }
typedef int32_t (*Callback)(int32_t, void*);
static inline Callback chooseCallback(bool none) { return none ? 0 : doubled; }
static inline bool isRed(Color c) { return c == ColorRed; }
static inline Color nextColor(Color c) { return c == ColorRed ? ColorGreen : ColorBlue; }
static inline short narrow(short a, signed char b, unsigned char c) { return (short)(a + b + c); }
static inline int32_t countNodes(const struct Node* node) { int32_t n = 0; for (; node; node = node->next) ++n; return n; }
static inline int32_t tagged(struct Tagged t) { return t.kind * 1000 + t.number * 100 + t.low * 10 + t.high; }
static inline int32_t afterFlags(struct Flags f) { return f.after + f.a; }
static inline size_t sizes(int which) {
    size_t all[] = {sizeof(Event), sizeof(struct Tagged), sizeof(struct Packed), sizeof(struct Rect), sizeof(struct Long), sizeof(struct Small)};
    return all[which];
}
static inline int32_t firstOf(const int32_t* _Nonnull numbers) { return numbers[0]; }
static inline Hidden* hide(int32_t* p) { return (Hidden*)p; }
static inline int32_t reveal(const Hidden* h) { return *(const int32_t*)h; }
static const int32_t fixedNumber = 12;
static int32_t ownCopy = 1;
#endif
