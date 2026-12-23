// The part of the debugger that lives inside of the program. The compiler puts
// a check in front of every statement, and this stops the program there and
// tells the debugger about it. So it works in the same way on every system and
// needs no special rights.
//
// The functions of the system are declared here, because its headers may be missing.

typedef unsigned char Byte;
typedef unsigned int Number;
typedef unsigned long long Address;

#ifdef _WIN32
void* __stdcall CreateThread(void* security, unsigned long long stack, unsigned long(__stdcall* start)(void*), void* data, unsigned long flags, unsigned long* id);
void __stdcall Sleep(unsigned long milliseconds);
int __stdcall ReadFile(void* file, void* buffer, unsigned long size, unsigned long* done, void* overlapped);
int __stdcall WriteFile(void* file, const void* buffer, unsigned long size, unsigned long* done, void* overlapped);
int __stdcall SetHandleInformation(void* object, unsigned long mask, unsigned long flags);
unsigned long __stdcall GetEnvironmentVariableA(const char* name, char* buffer, unsigned long size);
int __stdcall SetEnvironmentVariableA(const char* name, const char* value);
void* __stdcall GetCurrentProcess(void);
int __stdcall ReadProcessMemory(void* process, const void* from, void* to, unsigned long long size, unsigned long long* done);
int __stdcall WriteProcessMemory(void* process, void* to, const void* from, unsigned long long size, unsigned long long* done);
void* __stdcall SetUnhandledExceptionFilter(long(__stdcall* filter)(void*));
typedef void* Channel;
#else
int pthread_create(void* thread, const void* attributes, void* (*start)(void*), void* data);
int usleep(unsigned int microseconds);
long read(int file, void* buffer, unsigned long size);
long write(int file, const void* buffer, unsigned long size);
int pipe(int files[2]);
int fcntl(int file, int command, ...);
char* getenv(const char* name);
int unsetenv(const char* name);
void (*signal(int number, void (*handler)(int)))(int);
typedef int Channel;
#endif

/// One call of a function. The program has these on its stack.
struct Frame {
    struct Frame* caller;
    Number function;
    Number site; // The statement that runs.
    Number depth;
    Number unused;
    void* variables[];
};

enum { hasBreakpoint = 1, isWatched = 2 };
enum Command { Continue = 1, StepOver, StepIn, StepOut, Pause, SetBreakpoints, ReadMemory, WriteMemory, GetGlobals, Resume };
enum Message { Stopped = 1, Memory, Written, Globals };
enum Reason { AfterStep = 0, AtBreakpoint, AfterPause, AfterTrap, AfterCrash };

static _Thread_local struct Frame* newest;
static _Thread_local char threadMark; // Its address tells threads apart.

static int isConnected;
static Channel input;
static Channel output;
static Byte* sites; // The flags above for each place where the program can stop.
static const Number* lines;
static Number siteCount;
static void* const* globals;
static Number globalCount;

// How the program goes on. Only 'Continue' to 'Pause' are possible.
static int mode = Continue;
static int modeBefore = Continue; // What went on when the program stopped.
static const void* stepThread;
static Number stepDepth;
static Number stepSite;
static Number stepFunction;

static const void* stoppedThread; // The one that the debugger looks at.
static struct Frame* stoppedFrame;
static int mayGoOn;
static int isIgnored; // Whether the debugger did not want to stop there.
static int isSending;

static void rest(void) {
#ifdef _WIN32
    Sleep(1);
#else
    usleep(500);
#endif
}

static int receive(void* to, Address size) {
    Byte* place = to;
    while (size > 0) {
#ifdef _WIN32
        unsigned long done = 0;
        if (!ReadFile(input, place, (unsigned long)size, &done, 0) || done == 0) {
            return 0;
        }
#else
        const long done = read(input, place, size);
        if (done <= 0) {
            return 0;
        }
#endif
        place += done;
        size -= (Address)done;
    }
    return 1;
}

static void sendBytes(const void* from, Address size) {
    const Byte* place = from;
    while (size > 0) {
#ifdef _WIN32
        unsigned long done = 0;
        if (!WriteFile(output, place, (unsigned long)size, &done, 0)) {
            return;
        }
#else
        const long done = write(output, place, size);
        if (done <= 0) {
            return;
        }
#endif
        place += done;
        size -= (Address)done;
    }
}

/// Every message starts with its size and its kind.
static void startMessage(enum Message kind, Number size) {
    while (__atomic_exchange_n(&isSending, 1, __ATOMIC_ACQUIRE)) {
        rest();
    }
    const Number head[2] = {size, kind};
    sendBytes(head, sizeof head);
}

static void endMessage(void) { __atomic_store_n(&isSending, 0, __ATOMIC_RELEASE); }

static void watch(int isOn) {
    for (Number i = 0; i < siteCount; ++i) {
        if (isOn) {
            __atomic_fetch_or(&sites[i], isWatched, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_and(&sites[i], (Byte)~isWatched, __ATOMIC_RELAXED);
        }
    }
}

/// Waits until the debugger lets this thread go on. Returns 0 if it did not want to stop here.
static int stop(enum Reason reason, const char* text, Address length) {
    const void* none = 0;
    while (!__atomic_compare_exchange_n(&stoppedThread, &none, &threadMark, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        none = 0;
        rest();
    }
    stoppedFrame = newest;
    mayGoOn = 0;
    modeBefore = mode;
    mode = Continue;
    watch(1); // The other threads stop at their next statement.

    Number count = 0;
    for (const struct Frame* frame = newest; frame != 0 && count < 1000; frame = frame->caller) {
        ++count;
    }
    startMessage(Stopped, (Number)(16 + count * 16 + length));
    const Address thread = (Address)&threadMark;
    const Number head[2] = {reason, count};
    sendBytes(&thread, 8);
    sendBytes(head, 8);
    const struct Frame* frame = newest;
    for (Number i = 0; i < count; ++i, frame = frame->caller) {
        const Number place[2] = {frame->function, frame->site};
        const Address variables = (Address)frame->variables;
        sendBytes(place, 8);
        sendBytes(&variables, 8);
    }
    sendBytes(text, length);
    endMessage();

    while (!__atomic_load_n(&mayGoOn, __ATOMIC_ACQUIRE)) {
        rest();
    }
    const int isWanted = !isIgnored;
    __atomic_store_n(&stoppedThread, (const void*)0, __ATOMIC_RELEASE);
    return isWanted;
}

void __crucio_debug_reached(Number site) {
    // While another thread is stopped, this one waits.
    while (1) {
        const void* other = __atomic_load_n(&stoppedThread, __ATOMIC_ACQUIRE);
        if (other == 0 || other == &threadMark) {
            break;
        }
        rest();
    }
    const Byte flags = __atomic_load_n(&sites[site], __ATOMIC_RELAXED);
    if ((flags & hasBreakpoint) && stop(AtBreakpoint, "", 0)) {
        return;
    }
    const int how = __atomic_load_n(&mode, __ATOMIC_ACQUIRE);
    if (how == Pause) {
        stop(AfterPause, "", 0);
        return;
    }
    if (how == Continue || stepThread != &threadMark) {
        return;
    }
    const Number depth = newest->depth;
    if (how == StepOut ? depth >= stepDepth : how == StepOver && depth > stepDepth) {
        return;
    }
    // The rest of a line belongs to the same step. An earlier place is a new round of a loop.
    if (depth == stepDepth && newest->function == stepFunction && lines[site] == lines[stepSite] && site > stepSite) {
        return;
    }
    stop(AfterStep, "", 0);
}

void __crucio_debug_enter(struct Frame* frame) {
    frame->caller = newest;
    frame->depth = newest != 0 ? newest->depth + 1 : 0;
    newest = frame;
}

void __crucio_debug_leave(struct Frame* frame) { newest = frame->caller; }

/// Called before a failed check ends the program.
void __crucio_debug_trap(const char* text, Address length) {
    if (isConnected) {
        stop(AfterTrap, text, length);
    }
}

#ifdef _WIN32
static int readMemory(const void* from, void* to, Number size) {
    unsigned long long done = 0;
    return ReadProcessMemory(GetCurrentProcess(), from, to, size, &done) && done == size;
}

static int writeMemory(void* to, const void* from, Number size) {
    unsigned long long done = 0;
    return WriteProcessMemory(GetCurrentProcess(), to, from, size, &done) && done == size;
}

static long __stdcall onCrash(void* information) {
    (void)information;
    const char text[] = "the program used memory that does not belong to it";
    stop(AfterCrash, text, sizeof text - 1);
    return 0; // The system ends the program.
}
#else
static int memoryPipe[2];

/// The system checks the addresses that it is given, so bytes that go through a
/// pipe cannot crash the program.
static int moveMemory(void* to, const void* from, Number size) {
    while (size > 0) {
        const Number part = size < 512 ? size : 512;
        const long written = write(memoryPipe[1], from, part);
        if (written <= 0) {
            return 0;
        }
        const long done = read(memoryPipe[0], to, (unsigned long)written);
        if (done != written) {
            Byte unwanted[512];
            if (done < written) {
                read(memoryPipe[0], unwanted, (unsigned long)(written - (done > 0 ? done : 0)));
            }
            return 0;
        }
        from = (const Byte*)from + done;
        to = (Byte*)to + done;
        size -= (Number)done;
    }
    return 1;
}

static int readMemory(const void* from, void* to, Number size) { return moveMemory(to, from, size); }
static int writeMemory(void* to, const void* from, Number size) { return moveMemory(to, from, size); }

static void onCrash(int number) {
    const char memory[] = "the program used memory that does not belong to it";
    const char other[] = "the processor could not run the next instruction";
    const int isMemory = number == 11 || number == 10 || number == 7;
    stop(AfterCrash, isMemory ? memory : other, isMemory ? sizeof memory - 1 : sizeof other - 1);
    signal(number, 0); // The same instruction runs again and ends the program.
}
#endif

static void goOn(int how) {
    const struct Frame* frame = stoppedFrame;
    if (__atomic_load_n(&stoppedThread, __ATOMIC_ACQUIRE) == 0) {
        return;
    }
    isIgnored = how == Resume;
    if (isIgnored) {
        how = modeBefore; // Even a step goes on as if nothing had happened.
    } else {
        stepThread = stoppedThread;
        stepDepth = frame != 0 ? frame->depth : 0;
        stepSite = frame != 0 ? frame->site : 0;
        stepFunction = frame != 0 ? frame->function : ~0u;
    }
    __atomic_store_n(&mode, how, __ATOMIC_RELEASE);
    if (how == Continue) {
        watch(0);
    }
    __atomic_store_n(&mayGoOn, 1, __ATOMIC_RELEASE);
}

static Byte buffer[65536];

/// Does what the debugger asks for, also while the program runs.
static void listen(void) {
    Number head[2];
    while (receive(head, sizeof head)) {
        Number size = head[0];
        switch (head[1]) {
        case Continue:
        case StepOver:
        case StepIn:
        case StepOut:
        case Resume: goOn((int)head[1]); break;
        case Pause:
            __atomic_store_n(&mode, Pause, __ATOMIC_RELEASE);
            watch(1);
            break;
        case SetBreakpoints:
            for (Number i = 0; i < siteCount; ++i) {
                __atomic_fetch_and(&sites[i], (Byte)~hasBreakpoint, __ATOMIC_RELAXED);
            }
            for (; size >= 4; size -= 4) {
                Number site = 0;
                if (receive(&site, 4) && site < siteCount) {
                    __atomic_fetch_or(&sites[site], hasBreakpoint, __ATOMIC_RELAXED);
                }
            }
            break;
        case ReadMemory: {
            Address from = 0;
            Number wanted = 0;
            if (!receive(&from, 8) || !receive(&wanted, 4)) {
                return;
            }
            wanted = wanted < sizeof buffer ? wanted : (Number)sizeof buffer;
            const int isGood = readMemory((const void*)from, buffer, wanted);
            startMessage(Memory, isGood ? wanted : 0);
            sendBytes(buffer, isGood ? wanted : 0);
            endMessage();
            break;
        }
        case WriteMemory: {
            Address to = 0;
            if (!receive(&to, 8) || size - 8 > sizeof buffer || !receive(buffer, size - 8)) {
                return;
            }
            const Number isGood = (Number)writeMemory((void*)to, buffer, size - 8);
            startMessage(Written, 4);
            sendBytes(&isGood, 4);
            endMessage();
            break;
        }
        case GetGlobals:
            startMessage(Globals, globalCount * 8);
            sendBytes(globals, globalCount * 8);
            endMessage();
            break;
        default: return;
        }
    }
}

#ifdef _WIN32
static unsigned long __stdcall runListener(void* unused) {
#else
static void* runListener(void* unused) {
#endif
    (void)unused;
    listen();
    // The debugger is gone, so the program goes on alone.
    for (Number i = 0; i < siteCount; ++i) {
        __atomic_store_n(&sites[i], 0, __ATOMIC_RELAXED);
    }
    isConnected = 0;
    __atomic_store_n(&mode, Continue, __ATOMIC_RELEASE);
    __atomic_store_n(&mayGoOn, 1, __ATOMIC_RELEASE);
    return 0;
}

static Address readNumber(const char** text) {
    Address number = 0;
    for (; **text >= '0' && **text <= '9'; ++*text) {
        number = number * 10 + (Address)(**text - '0');
    }
    return number;
}

/// Runs before everything else. The first stop is here, so that the debugger can
/// say where the breakpoints are.
void __crucio_debug_start(Byte* newSites, const Number* newLines, Number newSiteCount, void* const* newGlobals, Number newGlobalCount) {
    const char name[] = "CRUCIO_DEBUGGER";
#ifdef _WIN32
    char value[64];
    const unsigned long length = GetEnvironmentVariableA(name, value, sizeof value);
    if (length == 0 || length >= sizeof value) {
        return;
    }
    const char* text = value;
    SetEnvironmentVariableA(name, 0); // Programs that this one starts are not debugged.
    input = (void*)readNumber(&text);
    ++text;
    output = (void*)readNumber(&text);
    SetHandleInformation(input, 1, 0);
    SetHandleInformation(output, 1, 0);
#else
    const char* text = getenv(name);
    if (text == 0) {
        return;
    }
    input = (int)readNumber(&text);
    ++text;
    output = (int)readNumber(&text);
    unsetenv(name);
    if (pipe(memoryPipe) != 0) {
        return;
    }
    fcntl(input, 2, 1); // Closed in programs that this one starts.
    fcntl(output, 2, 1);
    fcntl(memoryPipe[0], 2, 1);
    fcntl(memoryPipe[1], 2, 1);
#endif
    sites = newSites;
    lines = newLines;
    siteCount = newSiteCount;
    globals = newGlobals;
    globalCount = newGlobalCount;
    isConnected = 1;
#ifdef _WIN32
    CreateThread(0, 0, runListener, 0, 0, 0);
    SetUnhandledExceptionFilter(onCrash);
#else
    void* thread = 0;
    pthread_create(&thread, 0, runListener, 0);
    signal(4, onCrash);
    signal(8, onCrash);
    signal(11, onCrash);
#ifdef __APPLE__
    signal(10, onCrash);
#else
    signal(7, onCrash);
#endif
#endif
    stop(AfterStep, "", 0);
}
