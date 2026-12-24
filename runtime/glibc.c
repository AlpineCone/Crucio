// What programs for Linux need besides the C library of the system where they run.
// The compiler makes three files out of this: the start of a program, that of a
// shared library, and the functions that belong to neither glibc nor compiler-rt.
extern void* __dso_handle __attribute__((visibility("hidden")));

#if defined(START_PROGRAM)

typedef void Step(int count, char** arguments, char** environment);
extern Step* __preinit_array_start[] __attribute__((visibility("hidden")));
extern Step* __preinit_array_end[] __attribute__((visibility("hidden")));
extern Step* __init_array_start[] __attribute__((visibility("hidden")));
extern Step* __init_array_end[] __attribute__((visibility("hidden")));

/// Versions of glibc before 2.34 leave this to the program, and newer ones call it if
/// the program was made for an older one. The dynamic linker does the same at the end.
__attribute__((used, visibility("hidden"))) void __crucio_initialize(int count, char** arguments, char** environment) {
    for (Step** step = __preinit_array_start; step != __preinit_array_end; ++step) {
        (*step)(count, arguments, environment);
    }
    for (Step** step = __init_array_start; step != __init_array_end; ++step) {
        (*step)(count, arguments, environment);
    }
}

// Calls __libc_start_main(main, count, arguments, initialize, 0, atEnd, stack).
#ifdef __x86_64__
__asm__(".text\n"
        ".globl _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "    .cfi_startproc\n"
        "    .cfi_undefined rip\n" // Nothing called this, so debuggers stop here.
        "    xorl %ebp, %ebp\n"
        "    movq %rdx, %r9\n"
        "    popq %rsi\n"
        "    movq %rsp, %rdx\n"
        "    andq $-16, %rsp\n"
        "    pushq %rax\n"
        "    pushq %rsp\n"
        "    xorl %r8d, %r8d\n"
        "    leaq __crucio_initialize(%rip), %rcx\n"
        "    leaq main(%rip), %rdi\n"
        "    call *__libc_start_main@GOTPCREL(%rip)\n"
        "    hlt\n"
        "    .cfi_endproc\n"
        ".size _start, . - _start\n");
#else
__asm__(".text\n"
        ".globl _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "    .cfi_startproc\n"
        "    .cfi_undefined x30\n"
        "    mov x29, #0\n"
        "    mov x30, #0\n"
        "    mov x5, x0\n"
        "    ldr x1, [sp]\n"
        "    add x2, sp, #8\n"
        "    mov x6, sp\n"
        "    mov x4, #0\n"
        "    adrp x3, __crucio_initialize\n"
        "    add x3, x3, :lo12:__crucio_initialize\n"
        "    adrp x0, main\n"
        "    add x0, x0, :lo12:main\n"
        "    bl __libc_start_main\n"
        "    brk #0\n"
        "    .cfi_endproc\n"
        ".size _start, . - _start\n");
#endif

#elif defined(START_LIBRARY)

void __cxa_finalize(void* library);

/// Calls what the library gave to `atexit`, before it is gone.
__attribute__((destructor)) static void finish(void) { __cxa_finalize(&__dso_handle); }

#else

typedef unsigned long Device;
void* __dso_handle = &__dso_handle;

int __cxa_atexit(void (*function)(void*), void* argument, void* library);
int __cxa_at_quick_exit(void (*function)(void*), void* library);
int __register_atfork(void (*before)(void), void (*inParent)(void), void (*inChild)(void), void* library);

int atexit(void (*function)(void)) { return __cxa_atexit((void (*)(void*))function, 0, &__dso_handle); }
int at_quick_exit(void (*function)(void)) { return __cxa_at_quick_exit((void (*)(void*))function, &__dso_handle); }
int pthread_atfork(void (*before)(void), void (*inParent)(void), void (*inChild)(void)) {
    return __register_atfork(before, inParent, inChild, &__dso_handle);
}

// In glibc before 2.33, these have other names, and a number for the layout of the result.
#ifdef __x86_64__
enum { layout = 1 };
#else
enum { layout = 0 };
#endif
int __xstat(int version, const char* path, void* result);
int __lxstat(int version, const char* path, void* result);
int __fxstat(int version, int file, void* result);
int __fxstatat(int version, int folder, const char* path, void* result, int flags);
int __xmknod(int version, const char* path, unsigned mode, Device* device);
int __xmknodat(int version, int folder, const char* path, unsigned mode, Device* device);

// With 64 bits, both names mean the same.
int stat(const char* path, void* result) { return __xstat(layout, path, result); }
int stat64(const char* path, void* result) { return __xstat(layout, path, result); }
int lstat(const char* path, void* result) { return __lxstat(layout, path, result); }
int lstat64(const char* path, void* result) { return __lxstat(layout, path, result); }
int fstat(int file, void* result) { return __fxstat(layout, file, result); }
int fstat64(int file, void* result) { return __fxstat(layout, file, result); }
int fstatat(int folder, const char* path, void* result, int flags) { return __fxstatat(layout, folder, path, result, flags); }
int fstatat64(int folder, const char* path, void* result, int flags) { return __fxstatat(layout, folder, path, result, flags); }
int mknod(const char* path, unsigned mode, Device device) { return __xmknod(0, path, mode, &device); }
int mknodat(int folder, const char* path, unsigned mode, Device device) { return __xmknodat(0, folder, path, mode, &device); }

#endif
