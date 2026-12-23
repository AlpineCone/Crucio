#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace crucio {

/// Runs a program that was built for the debugger, and talks to
/// `runtime/debugger.c` inside of it.
class Control {
public:
    // The numbers are the same as in `runtime/debugger.c`.
    enum class Command : uint32_t { Continue = 1, StepOver, StepIn, StepOut, Pause, SetBreakpoints, ReadMemory, WriteMemory, GetGlobals, Resume };
    enum class Reason : uint32_t { Step, Breakpoint, Pause, Trap, Crash };

    struct Frame {
        uint32_t function = 0;
        uint32_t site = 0;
        uint64_t variables = 0; ///< Where the addresses of its variables are.
    };
    struct Event {
        enum class Kind { Stopped, Output, Ended };
        Kind kind = Kind::Ended;
        std::string text;     ///< The output, why the program stopped, or how it ended.
        bool isError = false; ///< Of output.
        int exitCode = 0;
        Reason reason = Reason::Step;
        uint64_t thread = 0;
        std::vector<Frame> frames; ///< The newest one is first.
    };

    explicit Control(std::function<void(Event)> onEvent) : onEvent(std::move(onEvent)) {}
    Control(const Control&) = delete;
    Control& operator=(const Control&) = delete;

    /// Starts the program, which stops before it does anything. Returns false
    /// and sets `problem` if that fails. Other threads use this object from here
    /// on, so it has to live as long as the process.
    bool start(const std::string& path, const std::vector<std::string>& arguments, std::string& problem);

    void go(Command command) { send(command, {}); }
    void setBreakpoints(const std::vector<uint32_t>& sites);
    /// Reads memory of the program. Returns false if there is none.
    bool read(uint64_t address, void* to, size_t size);
    bool write(uint64_t address, const void* from, size_t size);
    std::vector<uint64_t> globals();

    /// Gives text to the program as if it was typed.
    void type(const std::string& text);
    void closeInput();
    void kill();

private:
#ifdef _WIN32
    using Channel = void*;
    static constexpr Channel noChannel = nullptr;
#else
    using Channel = int;
    static constexpr Channel noChannel = -1;
#endif
    std::function<void(Event)> onEvent;
    Channel commands = noChannel;
    Channel messages = noChannel;
    Channel input = noChannel;
    Channel process = noChannel;
    std::mutex sending;

    std::mutex mutex; ///< For everything below.
    std::condition_variable changed;
    std::vector<uint8_t> answer;
    bool hasAnswer = false;
    bool isOpen = false;
    int openOutputs = 0;

    static bool receive(Channel from, void* to, size_t size);
    static long receiveSome(Channel from, void* to, size_t size);
    static bool sendAll(Channel to, const void* from, size_t size);
    static void close(Channel& channel);
    bool send(Command command, const std::vector<uint8_t>& content);
    /// Sends a question and waits for the answer.
    bool ask(Command command, const std::vector<uint8_t>& content, std::vector<uint8_t>& result);
    void listen();
    void readOutput(Channel from, bool isError);
    void waitForEnd();
};

} // namespace crucio
