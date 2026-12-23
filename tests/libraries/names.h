// Made by the Crucio compiler. Changes are lost when the library is built again.

#ifndef CRUCIO_NAMES_H
#define CRUCIO_NAMES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Thing Thing;
typedef struct more_shared_Thing more_shared_Thing;
typedef struct Box_int32_ Box_int32_;
typedef struct Box__Box_bool__ Box__Box_bool__;
typedef struct Shape Shape;
typedef struct Handle Handle;
typedef struct Mixed Mixed;
typedef struct Whole Whole;
typedef struct Empty Empty;
typedef struct struct_ struct_;
typedef struct Far Far;
typedef struct Box_int8_ Box_int8_;
typedef unsigned char vector_bool__8_ __attribute__((vector_size(8)));
typedef struct Private Private;
typedef float vector_float32__4_ __attribute__((vector_size(16)));
typedef struct Close Close;
typedef struct Inner Inner;

struct Thing {
    int32_t a;
};

struct more_shared_Thing {
    more_shared_Thing *next;
    const __int128 *numbers[3];
};

struct struct_ {
    int32_t b;
};

struct Close {
    int8_t a;
    int64_t b;
} __attribute__((packed));

struct Far {
    vector_float32__4_ a;
    Close b[2];
} __attribute__((aligned(32)));

struct Box_int8_ {
    int8_t item;
};

struct Inner {
    double b;
};

/// All fields are here, because C needs the size.
struct Private {
    int32_t a;
    Inner inner;
};

void clash(const Thing *first, const more_shared_Thing *second);

/// The first line.
/// The last one ends with a backslash
void pointers(const Thing *const *a, const Thing ***b, const int32_t (*c)[3], double (*d)[2][4], const void *e, const void *f);

void opaque(const Box_int32_ *a, const Box__Box_bool__ *b, const Shape *c, Handle *d, const Mixed *e, const Whole *f, const Empty *g, const struct_ *h);

void functions(void (*a)(const Thing *, more_shared_Thing *), void (*b)(const Thing *, more_shared_Thing *), void (*const *c)(const Thing *, more_shared_Thing *), int32_t (*(*d)(bool))(int32_t (*)(int8_t)), void (*e)(Thing));

void gone(int32_t, char char_, uint16_t b, uint32_t c, size_t d, ptrdiff_t e, float f, uint64_t g, bool h);

Private byValue(Far a, Box_int8_ b, vector_bool__8_ c, _Float16 d, Private (*e)(Private));

#ifdef __cplusplus
}
#endif

#endif
