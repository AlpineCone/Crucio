// SDL has its own way to gamepads with USB and Bluetooth, in 'hidapi/android/hid.cpp'. The settings turn that off, and
// then SDL needs only this. So no C++ is needed.
#include <jni.h>

static void JNICALL nothing(JNIEnv *env, jclass type)
{
}

#define NOTHING { "nothing", "()V", (void *)nothing }
JNINativeMethod HIDDeviceManager_tab[8] = { NOTHING, NOTHING, NOTHING, NOTHING, NOTHING, NOTHING, NOTHING, NOTHING };
