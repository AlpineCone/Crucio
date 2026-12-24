// The numbers that SDL needs to talk to the input method IBus, which it does over D-Bus. The headers of IBus
// itself have them as well, together with several hundred others that would be needed here.
#ifndef sdlIbus
#define sdlIbus

#include <limits.h> // SDL gets it from IBus too.

enum
{
    IBUS_SHIFT_MASK = 1 << 0,
    IBUS_LOCK_MASK = 1 << 1,
    IBUS_CONTROL_MASK = 1 << 2,
    IBUS_MOD1_MASK = 1 << 3,
    IBUS_MOD2_MASK = 1 << 4,
    IBUS_MOD5_MASK = 1 << 7,
    IBUS_SUPER_MASK = 1 << 26,
    IBUS_META_MASK = 1 << 28,

    IBUS_CAP_PREEDIT_TEXT = 1 << 0,
    IBUS_CAP_FOCUS = 1 << 3,
};

#endif
