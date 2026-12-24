// What programs for Android need besides the C library of the phone. The compiler makes two files
// out of this: the start of a shared library, and the functions that belong to neither the
// C library nor compiler-rt. An app is a shared library too, and the system calls its functions.
#include <android/log.h>
#include <linux/stat.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

extern void* __dso_handle __attribute__((visibility("hidden")));

#if defined(START_LIBRARY)

void __cxa_finalize(void* library);

/// Calls what the library gave to `atexit`, before it is gone.
__attribute__((destructor)) static void finish(void) { __cxa_finalize(&__dso_handle); }

#else

void* __dso_handle = &__dso_handle;

int __cxa_atexit(void (*function)(void*), void* argument, void* library);
int __register_atfork(void (*before)(void), void (*inParent)(void), void (*inChild)(void), void* library);
int* __errno(void);

int atexit(void (*function)(void)) { return __cxa_atexit((void (*)(void*))function, 0, &__dso_handle); }
int pthread_atfork(void (*before)(void), void (*inParent)(void), void (*inChild)(void)) {
    return __register_atfork(before, inParent, inChild, &__dso_handle);
}

/// The library of Crucio uses the name from other systems with Linux.
int* __errno_location(void) { return __errno(); }

/// Apps have no console, so what they print goes to the log of the phone, line by line.
ssize_t write(int file, const void* data, size_t size) {
    static char line[1000];
    static size_t length;
    static _Atomic int isBusy;
    if (file != STDOUT_FILENO && file != STDERR_FILENO) {
        return syscall(SYS_write, file, data, size);
    }
    while (__c11_atomic_exchange(&isBusy, 1, __ATOMIC_ACQUIRE)) {
    }
    for (size_t i = 0; i < size; ++i) {
        const char letter = ((const char*)data)[i];
        if (letter != '\n') {
            line[length++] = letter;
        }
        if (letter == '\n' || length == sizeof line - 1) {
            line[length] = 0;
            __android_log_write(file == STDERR_FILENO ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO, "crucio", line);
            length = 0;
        }
    }
    __c11_atomic_store(&isBusy, 0, __ATOMIC_RELEASE);
    return (ssize_t)size;
}

/// Android 10 has no `statx`, and ends programs that ask Linux for it.
int statx(int folder, const char* path, int flags, unsigned mask, struct statx* result) {
    struct stat found;
    if (fstatat(folder, path, &found, flags) != 0) {
        return -1;
    }
    (void)mask;
    memset(result, 0, sizeof *result);
    result->stx_mask = STATX_BASIC_STATS;
    result->stx_blksize = found.st_blksize;
    result->stx_nlink = found.st_nlink;
    result->stx_uid = found.st_uid;
    result->stx_gid = found.st_gid;
    result->stx_mode = found.st_mode;
    result->stx_ino = found.st_ino;
    result->stx_size = found.st_size;
    result->stx_blocks = found.st_blocks;
    result->stx_atime.tv_sec = found.st_atim.tv_sec;
    result->stx_atime.tv_nsec = found.st_atim.tv_nsec;
    result->stx_ctime.tv_sec = found.st_ctim.tv_sec;
    result->stx_ctime.tv_nsec = found.st_ctim.tv_nsec;
    result->stx_mtime.tv_sec = found.st_mtim.tv_sec;
    result->stx_mtime.tv_nsec = found.st_mtim.tv_nsec;
    return 0;
}

#endif
