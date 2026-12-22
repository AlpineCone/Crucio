/* Uses the library through its header. shapesTest.cpp has the same code as C++. */
#include "shapes.h"

#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
#define RUN runCppTest
extern "C"
#else
#define RUN runCTest
#endif
int RUN(void);

static int64_t visit(int64_t number, const Point *point) { return number * 100 + point->y; }

static int failures = 0;
static void expect(int line, long long got, long long wanted) {
    if (got != wanted) {
        printf("line %d: %lld instead of %lld\n", line, got, wanted);
        ++failures;
    }
}
#define EXPECT(got, wanted) expect(__LINE__, (long long)(got), wanted)

int RUN(void) {
    Point point = {10, 20};
    Point next = {3, 0};
    Frame frame;
    Mixed mixed = {Color_Green, 5};
    struct HelperData data = {0};
    char text[32];
    int32_t before;

    EXPECT(shapesAdd(40, 2), 42);
    before = shapesCount(shapesCounter(), 0);
    EXPECT(shapesCount(shapesCounter(), 5), before + 5);
    shapesMove(&point, Level_Low);
    EXPECT(point.x, 9);
    EXPECT(point.y, 40);
    shapesMove(&point, Level_High);
    EXPECT(point.x, 109);

    memset(&frame, 0, sizeof frame);
    EXPECT(shapesVisit(&frame), -1);
    frame.origin.y = 1000;
    frame.corners[1].y = 7;
    frame.int_ = 1.5f;
    frame.next = &next;
    frame.grid[1][2] = 200;
    frame.callback = visit;
    frame.color = Color_Blue;
    EXPECT(shapesVisit(&frame), 4000 + 7 + 3 + 200 + 2000);

    EXPECT(shapesLevel(true), Level_High);
    EXPECT(shapesLevel(false), -1);
    EXPECT(shapesColor(&mixed, Color_Blue), Color_Blue);
    EXPECT(shapesColor(&mixed, Color_Green), Color_Red);
    EXPECT(shapesDescribe(&point, text, sizeof text), 9);
    EXPECT(memcmp(text, "(109, 80)", 9), 0);
    EXPECT(shapesDescribe(&point, text, 8), 0);
    shapesFill(&data, NULL);
    EXPECT(data.value, 7);
    shapesFill(&data, &data);
    EXPECT(data.value, 8);
    EXPECT(shapesPick()(6), 7);
    EXPECT(shapesCut(70000 - 1), 111 * 100000LL + 4463);
    EXPECT(shapesCut(200), -56 * 100000LL + 200);
    before = 0x12345680;
    EXPECT(shapesSmall((int8_t)before, (uint8_t)before, (int16_t)before, (uint16_t)before, (char)(before >> 8), before != 0),
           -128 + 128 + 22144 + 22144 + 0x56 + 1);
    return failures;
}
