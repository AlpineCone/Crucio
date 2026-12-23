#include "debugger/Control.h"

#include <llvm/Support/Program.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <system_error>
#include <thread>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace crucio {

namespace {

constexpr const char* channelVariable = "CRUCIO_DEBUGGER";

void append(std::vector<uint8_t>& bytes, const void* data, size_t size) {
    const auto* from = static_cast<const uint8_t*>(data);
    bytes.insert(bytes.end(), from, from + size);
}

/// How many bytes at the end are the start of a letter whose rest is missing.
size_t unfinishedLetter(const std::string& text) {
    for (size_t back = 1; back <= 3 && back <= text.size(); ++back) {
        const auto byte = static_cast<unsigned char>(text[text.size() - back]);
        if (byte >= 0xC0) {
            const size_t needed = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : 2;
            return needed > back ? back : 0;
        }
        if (byte < 0x80) {
            return 0;
        }
    }
    return 0;
}

} // namespace

#ifdef _WIN32

long Control::receiveSome(Channel from, void* to, size_t size) {
    DWORD done = 0;
    return ReadFile(from, to, static_cast<DWORD>(size), &done, nullptr) ? static_cast<long>(done) : 0;
}

bool Control::sendAll(Channel to, const void* from, size_t size) {
    DWORD done = 0;
    return size == 0 || (WriteFile(to, from, static_cast<DWORD>(size), &done, nullptr) && done == size);
}

void Control::close(Channel& channel) {
    if (channel != noChannel) {
        CloseHandle(channel);
        channel = noChannel;
    }
}

bool Control::start(const std::string& path, const std::vector<std::string>& arguments, std::string& problem) {
    // Of each pipe, the program gets one end.
    HANDLE ends[5][2] = {};
    for (size_t i = 0; i < 5; ++i) {
        const bool programReads = i == 0 || i == 3;
        if (!CreatePipe(&ends[i][0], &ends[i][1], nullptr, 0) ||
            !SetHandleInformation(ends[i][programReads ? 0 : 1], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
            problem = "the system has no pipes left";
            return false;
        }
    }
    std::vector<llvm::StringRef> all = {path};
    all.insert(all.end(), arguments.begin(), arguments.end());
    llvm::ErrorOr<std::wstring> command = llvm::sys::flattenWindowsCommandLine(all);
    if (!command) {
        problem = command.getError().message();
        return false;
    }
    const std::string value = std::format("{},{}", reinterpret_cast<uintptr_t>(ends[3][0]), reinterpret_cast<uintptr_t>(ends[4][1]));
    SetEnvironmentVariableA(channelVariable, value.c_str());
    STARTUPINFOW startup = {};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = ends[0][0];
    startup.hStdOutput = ends[1][1];
    startup.hStdError = ends[2][1];
    PROCESS_INFORMATION made = {};
    // The program ends together with the debugger.
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    const bool isStarted = CreateProcessW(nullptr, command->data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &made);
    const DWORD failure = GetLastError();
    SetEnvironmentVariableA(channelVariable, nullptr);
    for (size_t i = 0; i < 5; ++i) {
        CloseHandle(ends[i][i == 0 || i == 3 ? 0 : 1]);
    }
    if (!isStarted) {
        problem = std::system_category().message(static_cast<int>(failure));
        return false;
    }
    AssignProcessToJobObject(job, made.hProcess);
    ResumeThread(made.hThread);
    CloseHandle(made.hThread);
    process = made.hProcess;
    input = ends[0][1];
    commands = ends[3][1];
    messages = ends[4][0];
    isOpen = true;
    openOutputs = 2;
    std::thread([this, output = ends[1][0]] { readOutput(output, false); }).detach();
    std::thread([this, output = ends[2][0]] { readOutput(output, true); }).detach();
    std::thread([this] { listen(); }).detach();
    std::thread([this] { waitForEnd(); }).detach();
    return true;
}

void Control::kill() {
    if (process != noChannel) {
        TerminateProcess(process, 1);
    }
}

#else

long Control::receiveSome(Channel from, void* to, size_t size) {
    long done = 0;
    do {
        done = ::read(from, to, size);
    } while (done < 0 && errno == EINTR);
    return done;
}

bool Control::sendAll(Channel to, const void* from, size_t size) {
    const auto* place = static_cast<const char*>(from);
    while (size > 0) {
        const long done = ::write(to, place, size);
        if (done < 0 && errno == EINTR) {
            continue;
        }
        if (done <= 0) {
            return false;
        }
        place += done;
        size -= static_cast<size_t>(done);
    }
    return true;
}

void Control::close(Channel& channel) {
    if (channel != noChannel) {
        ::close(channel);
        channel = noChannel;
    }
}

bool Control::start(const std::string& path, const std::vector<std::string>& arguments, std::string& problem) {
    std::signal(SIGPIPE, SIG_IGN); // The program may end while it is told something.
    // Of each pipe, the program gets one end, as the file with the number of the pipe.
    int ends[5][2] = {};
    for (auto& pair : ends) {
        if (pipe(pair) != 0) {
            problem = std::strerror(errno);
            return false;
        }
        for (int& end : pair) {
            // Numbers that are not in the way of those in the program.
            const int moved = fcntl(end, F_DUPFD_CLOEXEC, 20);
            ::close(end);
            end = moved;
        }
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (int i = 0; i < 5; ++i) {
        posix_spawn_file_actions_adddup2(&actions, ends[i][i == 0 || i == 3 ? 0 : 1], i);
    }
    // The program must not ignore what is ignored here.
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    posix_spawnattr_setsigdefault(&attributes, &signals);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF);
    std::vector<char*> words = {const_cast<char*>(path.c_str())};
    for (const std::string& argument : arguments) {
        words.push_back(const_cast<char*>(argument.c_str()));
    }
    words.push_back(nullptr);
    setenv(channelVariable, "3,4", 1);
#ifdef __APPLE__
    char** variables = *_NSGetEnviron();
#else
    char** variables = environ;
#endif
    const int failure = posix_spawn(&process, path.c_str(), &actions, &attributes, words.data(), variables);
    unsetenv(channelVariable);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    for (int i = 0; i < 5; ++i) {
        ::close(ends[i][i == 0 || i == 3 ? 0 : 1]);
    }
    if (failure != 0) {
        process = noChannel;
        problem = std::strerror(failure);
        return false;
    }
    input = ends[0][1];
    commands = ends[3][1];
    messages = ends[4][0];
    isOpen = true;
    openOutputs = 2;
    std::thread([this, output = ends[1][0]] { readOutput(output, false); }).detach();
    std::thread([this, output = ends[2][0]] { readOutput(output, true); }).detach();
    std::thread([this] { listen(); }).detach();
    std::thread([this] { waitForEnd(); }).detach();
    return true;
}

void Control::kill() {
    const std::lock_guard lock(mutex);
    if (process != noChannel) {
        ::kill(process, SIGKILL);
    }
}

#endif

bool Control::receive(Channel from, void* to, size_t size) {
    auto* place = static_cast<char*>(to);
    while (size > 0) {
        const long done = receiveSome(from, place, size);
        if (done <= 0) {
            return false;
        }
        place += done;
        size -= static_cast<size_t>(done);
    }
    return true;
}

bool Control::send(Command command, const std::vector<uint8_t>& content) {
    const std::lock_guard lock(sending);
    const uint32_t head[2] = {static_cast<uint32_t>(content.size()), static_cast<uint32_t>(command)};
    return commands != noChannel && sendAll(commands, head, sizeof head) && sendAll(commands, content.data(), content.size());
}

bool Control::ask(Command command, const std::vector<uint8_t>& content, std::vector<uint8_t>& result) {
    {
        const std::lock_guard lock(mutex);
        if (!isOpen) {
            return false;
        }
        hasAnswer = false;
    }
    if (!send(command, content)) {
        return false;
    }
    std::unique_lock lock(mutex);
    changed.wait(lock, [this] { return hasAnswer || !isOpen; });
    if (!hasAnswer) {
        return false;
    }
    hasAnswer = false;
    result = std::move(answer);
    return true;
}

void Control::setBreakpoints(const std::vector<uint32_t>& sites) {
    std::vector<uint8_t> content;
    append(content, sites.data(), sites.size() * sizeof(uint32_t));
    send(Command::SetBreakpoints, content);
}

bool Control::read(uint64_t address, void* to, size_t size) {
    constexpr size_t largest = 65536;
    auto* place = static_cast<uint8_t*>(to);
    while (size > 0) {
        const auto part = static_cast<uint32_t>(std::min(size, largest));
        std::vector<uint8_t> question;
        append(question, &address, sizeof address);
        append(question, &part, sizeof part);
        std::vector<uint8_t> bytes;
        if (!ask(Command::ReadMemory, question, bytes) || bytes.size() != part) {
            return false;
        }
        std::memcpy(place, bytes.data(), part);
        place += part;
        address += part;
        size -= part;
    }
    return true;
}

bool Control::write(uint64_t address, const void* from, size_t size) {
    std::vector<uint8_t> question;
    append(question, &address, sizeof address);
    append(question, from, size);
    std::vector<uint8_t> result;
    return ask(Command::WriteMemory, question, result) && std::ranges::any_of(result, [](uint8_t byte) { return byte != 0; });
}

std::vector<uint64_t> Control::globals() {
    std::vector<uint8_t> bytes;
    ask(Command::GetGlobals, {}, bytes);
    std::vector<uint64_t> result(bytes.size() / sizeof(uint64_t));
    if (!result.empty()) {
        std::memcpy(result.data(), bytes.data(), result.size() * sizeof(uint64_t));
    }
    return result;
}

void Control::type(const std::string& text) {
    if (input != noChannel) {
        sendAll(input, text.data(), text.size());
    }
}

void Control::closeInput() { close(input); }

/// Reads what the program tells about itself, until it ends.
void Control::listen() {
    uint32_t head[2] = {};
    while (receive(messages, head, sizeof head)) {
        std::vector<uint8_t> content(head[0]);
        if (!content.empty() && !receive(messages, content.data(), content.size())) {
            break;
        }
        if (head[1] != 1) {
            const std::lock_guard lock(mutex);
            answer = std::move(content);
            hasAnswer = true;
            changed.notify_all();
            continue;
        }
        Event event;
        event.kind = Event::Kind::Stopped;
        uint32_t numbers[2] = {}; // The reason, and how many calls there are.
        if (content.size() < 16) {
            break;
        }
        std::memcpy(&event.thread, content.data(), 8);
        std::memcpy(numbers, content.data() + 8, 8);
        event.reason = static_cast<Reason>(numbers[0]);
        event.frames.resize(std::min<size_t>(numbers[1], (content.size() - 16) / 16));
        size_t position = 16;
        for (Frame& frame : event.frames) {
            std::memcpy(&frame.function, content.data() + position, 4);
            std::memcpy(&frame.site, content.data() + position + 4, 4);
            std::memcpy(&frame.variables, content.data() + position + 8, 8);
            position += 16;
        }
        event.text.assign(content.begin() + static_cast<ptrdiff_t>(position), content.end());
        onEvent(std::move(event));
    }
    const std::lock_guard lock(mutex);
    isOpen = false;
    changed.notify_all();
}

void Control::readOutput(Channel from, bool isError) {
    std::string text;
    char buffer[4096];
    while (true) {
        const long done = receiveSome(from, buffer, sizeof buffer);
        if (done <= 0) {
            break;
        }
        text.append(buffer, static_cast<size_t>(done));
        const size_t rest = unfinishedLetter(text);
        if (text.size() == rest) {
            continue;
        }
        Event event;
        event.kind = Event::Kind::Output;
        event.isError = isError;
        event.text = text.substr(0, text.size() - rest);
        text.erase(0, text.size() - rest);
        onEvent(std::move(event));
    }
    const std::lock_guard lock(mutex);
    --openOutputs;
    changed.notify_all();
}

void Control::waitForEnd() {
    Event event;
#ifdef _WIN32
    WaitForSingleObject(process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process, &code);
    event.exitCode = static_cast<int>(code);
    if (code >= 0xC0000000) {
        event.text = std::format("the system stopped the program (0x{:X})", static_cast<uint32_t>(code));
    }
#else
    int status = 0;
    siginfo_t information = {};
    // It keeps its number until it is not needed any more.
    while (waitid(P_PID, static_cast<id_t>(process), &information, WEXITED | WNOWAIT) != 0 && errno == EINTR) {
    }
    {
        const std::lock_guard lock(mutex);
        while (waitpid(process, &status, 0) < 0 && errno == EINTR) {
        }
        process = noChannel;
    }
    if (WIFSIGNALED(status)) {
        event.exitCode = 128 + WTERMSIG(status);
        event.text = std::format("the program was stopped: {}", strsignal(WTERMSIG(status)));
    } else {
        event.exitCode = WEXITSTATUS(status);
    }
#endif
    {
        // The output comes first. Programs that this one has started may keep it open.
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::milliseconds(500), [this] { return openOutputs == 0; });
    }
    onEvent(std::move(event));
}

} // namespace crucio
