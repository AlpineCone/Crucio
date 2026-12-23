// What '@available' and '__builtin_available' call in C and Objective-C. It is
// in a library of the C compiler, which Crucio does not need otherwise, so the
// compiler adds this file to programs for macOS with C files or libraries.
typedef struct {
    unsigned platform;
    unsigned version;
} BuildVersion;

extern _Bool _availability_version_check(unsigned count, const BuildVersion* versions);

__attribute__((weak, visibility("hidden"))) int __isPlatformVersionAtLeast(unsigned platform, unsigned major, unsigned minor, unsigned patch) {
    const BuildVersion wanted = {platform, major << 16 | minor << 8 | patch};
    return _availability_version_check(1, &wanted);
}

__attribute__((weak, visibility("hidden"))) int __isOSVersionAtLeast(int major, int minor, int patch) {
    return __isPlatformVersionAtLeast(1, major, minor, patch);
}
