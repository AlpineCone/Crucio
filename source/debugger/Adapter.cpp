#include "debugger/Adapter.h"

#include "backend/DebugMap.h"
#include "debugger/Control.h"
#include "debugger/Values.h"
#include "driver/Build.h"
#include "semantic/Module.h"
#include "server/Messages.h"

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/Program.h>

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <utility>
#include <variant>

namespace crucio {

namespace json = llvm::json;

namespace {

using Command = Control::Command;
using Reason = Control::Reason;
using Event = Control::Event;

/// Text that can be sent. A program may write any bytes.
std::string sendable(const std::string& text) { return json::isUTF8(text) ? text : json::fixUTF8(text); }

std::string stringIn(const json::Object& object, llvm::StringRef name) { return object.getString(name).value_or("").str(); }

std::vector<std::string> stringsIn(const json::Object& object, llvm::StringRef name) {
    std::vector<std::string> result;
    if (const json::Array* list = object.getArray(name)) {
        for (const json::Value& value : *list) {
            result.push_back(value.getAsString().value_or("").str());
        }
    }
    return result;
}

class Adapter {
public:
    int run() {
        std::thread([this] { readRequests(); }).detach();
        while (!isDone) {
            std::variant<json::Object, Event> next;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [this] { return !queue.empty() || isClosed; });
                if (queue.empty()) {
                    break; // The editor is gone.
                }
                next = std::move(queue.front());
                queue.pop_front();
            }
            if (auto* request = std::get_if<json::Object>(&next)) {
                handle(*request);
            } else {
                handle(std::move(std::get<Event>(next)));
            }
        }
        control.kill();
        for (int i = 0; i < 100 && isRunning; ++i) {
            // The file of the program can be removed only after its end.
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const std::lock_guard lock(mutex);
            isRunning = std::ranges::none_of(queue, [](const auto& one) {
                const auto* event = std::get_if<Event>(&one);
                return event != nullptr && event->kind == Event::Kind::Ended;
            });
        }
        values.reset();
        built.reset(); // Removes its file.
        return 0;
    }

private:
    struct Breakpoint {
        std::string condition;
        std::string message; ///< Printed instead of stopping.
        uint64_t wantedHits = 0;
        uint64_t hits = 0;
    };
    /// What the editor can open: the variables of a call, the globals, or the parts of a value.
    struct Opened {
        enum class Kind { Locals, Globals, Parts };
        Kind kind = Kind::Locals;
        size_t frame = 0;
        DebugValue value{};
    };

    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::variant<json::Object, Event>> queue;
    bool isClosed = false;

    int64_t lastNumber = 0;
    bool isDone = false;
    bool isRunning = false; ///< Whether there is a program.
    bool isConfigured = false;
    bool stopsAtEntry = false;
    bool isWaitingToStart = false; ///< Whether the program is in front of its first statement.

    std::unique_ptr<DebuggedProgram> built = std::make_unique<DebuggedProgram>();
    std::unique_ptr<Values> values;
    std::vector<uint64_t> globals;
    std::map<std::string, std::map<uint32_t, Breakpoint>> breakpoints; ///< By file and by site.
    std::vector<uint64_t> threads; ///< The number of a thread is its place here plus 1.
    std::optional<Event> stop;     ///< Set while the program stands still.
    std::vector<Opened> opened;
    Control control{[this](Event event) {
        const std::lock_guard lock(mutex);
        queue.emplace_back(std::move(event));
        changed.notify_one();
    }};

    void readRequests() {
        std::string content;
        while (readMessage(content)) {
            llvm::Expected<json::Value> message = json::parse(content);
            if (!message) {
                llvm::consumeError(message.takeError());
                continue;
            }
            if (json::Object* object = message->getAsObject()) {
                const std::lock_guard lock(mutex);
                queue.emplace_back(std::move(*object));
                changed.notify_one();
            }
        }
        const std::lock_guard lock(mutex);
        isClosed = true;
        changed.notify_one();
    }

    // ------------------------------------------------------------ messages

    void sendEvent(llvm::StringRef name, json::Object body = {}) {
        sendMessage(json::Object{{"seq", ++lastNumber}, {"type", "event"}, {"event", name}, {"body", std::move(body)}});
    }

    void print(const std::string& text, llvm::StringRef category) {
        if (!text.empty()) {
            sendEvent("output", json::Object{{"category", category}, {"output", sendable(text)}});
        }
    }

    void handle(const json::Object& request) {
        const std::string command = stringIn(request, "command");
        const json::Object empty;
        const json::Object* given = request.getObject("arguments");
        std::string problem;
        std::function<void()> afterwards;
        json::Object body = answer(command, given != nullptr ? *given : empty, problem, afterwards);
        json::Object reply{{"seq", ++lastNumber}, {"type", "response"}, {"command", command}, {"success", problem.empty()}};
        reply["request_seq"] = request.getInteger("seq").value_or(0);
        if (problem.empty()) {
            reply["body"] = std::move(body);
        } else {
            reply["message"] = sendable(problem);
            reply["body"] = json::Object{{"error", json::Object{{"id", 1}, {"format", sendable(problem)}, {"showUser", command == "launch"}}}};
        }
        sendMessage(std::move(reply));
        if (afterwards) {
            afterwards();
        }
    }

    json::Object answer(const std::string& command, const json::Object& given, std::string& problem, std::function<void()>& afterwards) {
        if (command == "initialize") {
            return json::Object{{"supportsConfigurationDoneRequest", true},
                    {"supportsConditionalBreakpoints", true},
                    {"supportsHitConditionalBreakpoints", true},
                    {"supportsLogPoints", true},
                    {"supportsEvaluateForHovers", true},
                    {"supportsSetVariable", true},
                    {"supportsTerminateRequest", true},
                    {"supportsExceptionInfoRequest", true}};
        }
        if (command == "launch") {
            if (launch(given, problem)) {
                afterwards = [this] { sendEvent("initialized"); };
            }
            return {};
        }
        if (command == "setBreakpoints") {
            return setBreakpoints(given);
        }
        if (command == "configurationDone") {
            isConfigured = true;
            afterwards = [this] { begin(); };
            return {};
        }
        if (command == "setExceptionBreakpoints" || command == "setFunctionBreakpoints") {
            return json::Object{{"breakpoints", json::Array()}};
        }
        if (command == "threads") {
            json::Array list;
            for (size_t i = 0; i < std::max<size_t>(threads.size(), 1); ++i) {
                list.push_back(json::Object{{"id", static_cast<int64_t>(i + 1)}, {"name", i == 0 ? std::string("main") : std::format("thread {}", i + 1)}});
            }
            return json::Object{{"threads", std::move(list)}};
        }
        if (command == "pause") {
            if (!stop) {
                control.go(Command::Pause);
            }
            return {};
        }
        if (command == "disconnect" || command == "terminate") {
            if (command == "disconnect" || !isRunning) {
                afterwards = [this] { isDone = true; };
            } else {
                control.kill(); // Its end is an event of its own.
            }
            return {};
        }
        if (command == "crucio/input") {
            control.type(stringIn(given, "text"));
            if (given.getBoolean("isLast").value_or(false)) {
                control.closeInput();
            }
            return {};
        }
        if (!stop) {
            problem = "the program is running";
            return {};
        }
        if (command == "continue") {
            afterwards = [this] { go(Command::Continue); };
            return json::Object{{"allThreadsContinued", true}};
        }
        if (command == "next" || command == "stepIn" || command == "stepOut") {
            afterwards = [this, command] { go(command == "next" ? Command::StepOver : command == "stepIn" ? Command::StepIn : Command::StepOut); };
            return {};
        }
        if (command == "stackTrace") {
            return stackTrace(given);
        }
        if (command == "scopes") {
            const auto frame = static_cast<size_t>(given.getInteger("frameId").value_or(1) - 1);
            json::Array list;
            list.push_back(json::Object{{"name", "Variables"}, {"presentationHint", "locals"}, {"expensive", false}, {"variablesReference", open({.kind = Opened::Kind::Locals, .frame = frame})}});
            if (!built->map().globals.empty()) {
                list.push_back(json::Object{{"name", "Globals"}, {"expensive", false}, {"variablesReference", open({.kind = Opened::Kind::Globals})}});
            }
            return json::Object{{"scopes", std::move(list)}};
        }
        if (command == "variables") {
            json::Array list;
            for (const DebugPart& part : partsOf(given.getInteger("variablesReference").value_or(0))) {
                json::Object one = describe(part.value, "value");
                one["name"] = sendable(part.name);
                list.push_back(std::move(one));
            }
            return json::Object{{"variables", std::move(list)}};
        }
        if (command == "setVariable") {
            return setVariable(given, problem);
        }
        if (command == "evaluate") {
            const auto frame = static_cast<size_t>(given.getInteger("frameId").value_or(1) - 1);
            const std::optional<DebugValue> value = values->evaluate(stringIn(given, "expression"), finderIn(frame), problem);
            return value ? describe(*value, "result") : json::Object();
        }
        if (command == "exceptionInfo") {
            return json::Object{{"exceptionId", stop->reason == Reason::Crash ? "crash" : "failed check"}, {"description", sendable(stop->text)}, {"breakMode", "always"}};
        }
        problem = std::format("the debugger does not know '{}'", command);
        return {};
    }

    // ------------------------------------------------------------ start and end

    bool launch(const json::Object& given, std::string& problem) {
        if (isRunning) {
            problem = "a program is running already";
            return false;
        }
        // `program` is a Crucio file or the folder of a project.
        const std::string source = stringIn(given, "program");
        std::vector<std::string> arguments = stringsIn(given, "options");
        const bool isFile = source.ends_with(".cru") && std::filesystem::path(source).filename() != "project.cru";
        if (isFile) {
            arguments.push_back(source);
        } else {
            if (!source.empty()) {
                const std::filesystem::path path(source);
                arguments.push_back("--project");
                arguments.push_back(source.ends_with(".cru") ? path.parent_path().generic_string() : source);
            }
            if (const std::string output = stringIn(given, "output"); !output.empty()) {
                arguments.push_back(output);
            }
        }
        const std::vector<std::string> own = stringsIn(given, "args");

        // The compiler prints its messages, and the editor shows them.
        std::ostringstream messages;
        std::streambuf* before = std::cerr.rdbuf(messages.rdbuf());
        const bool isBuilt = built->build(arguments);
        std::cerr.rdbuf(before);
        print(messages.str(), isBuilt ? "console" : "stderr");
        if (!isBuilt) {
            problem = "the program could not be built";
            return false;
        }
        std::vector<std::string> all = built->arguments();
        all.insert(all.end(), own.begin(), own.end());
        stopsAtEntry = given.getBoolean("stopOnEntry").value_or(false);

        std::error_code failure;
        const std::string path = std::filesystem::absolute(built->path(), failure).string();
        if (const std::string folder = stringIn(given, "cwd"); !folder.empty()) {
            std::filesystem::current_path(folder, failure);
            if (failure) {
                problem = std::format("the program cannot start in '{}': {}", folder, failure.message());
                return false;
            }
        }
        if (!control.start(path, all, problem)) {
            problem = "the program could not be started: " + problem;
            return false;
        }
        values = std::make_unique<Values>(built->program(), built->target(), control);
        isRunning = true;
        return true;
    }

    /// Lets the program run as soon as it is ready and the breakpoints are known.
    void begin() {
        if (!isConfigured || !isWaitingToStart) {
            return;
        }
        isWaitingToStart = false;
        sendBreakpoints();
        control.go(stopsAtEntry ? Command::StepIn : Command::Continue);
    }

    void go(Command command) {
        stop.reset();
        opened.clear();
        control.go(command);
    }

    void handle(Event event) {
        switch (event.kind) {
        case Event::Kind::Output: print(event.text, event.isError ? "stderr" : "stdout"); return;
        case Event::Kind::Ended:
            isRunning = false;
            stop.reset();
            print(event.text.empty() ? "" : event.text + "\n", "console");
            sendEvent("exited", json::Object{{"exitCode", event.exitCode}});
            sendEvent("terminated");
            return;
        case Event::Kind::Stopped: break;
        }
        if (event.frames.empty() && event.reason == Reason::Step) {
            globals = control.globals();
            isWaitingToStart = true;
            begin();
            return;
        }
        if (event.reason == Reason::Breakpoint && !stopsHere(event)) {
            control.go(Command::Resume);
            return;
        }
        if (!std::ranges::contains(threads, event.thread)) {
            threads.push_back(event.thread);
        }
        const auto thread = std::ranges::find(threads, event.thread) - threads.begin() + 1;
        json::Object body{{"threadId", thread}, {"allThreadsStopped", true}};
        switch (event.reason) {
        case Reason::Step: body["reason"] = stopsAtEntry ? "entry" : "step"; break;
        case Reason::Breakpoint: body["reason"] = "breakpoint"; break;
        case Reason::Pause: body["reason"] = "pause"; break;
        case Reason::Trap:
        case Reason::Crash:
            body["reason"] = "exception";
            body["description"] = event.reason == Reason::Crash ? "The program crashed" : "A check failed";
            body["text"] = sendable(event.text);
            break;
        }
        stopsAtEntry = false;
        stop = std::move(event);
        sendEvent("stopped", std::move(body));
    }

    // ------------------------------------------------------------ breakpoints

    json::Object setBreakpoints(const json::Object& given) {
        const json::Object* source = given.getObject("source");
        const std::string path = source != nullptr ? stringIn(*source, "path") : "";
        std::map<uint32_t, Breakpoint>& known = breakpoints[path];
        const std::map<uint32_t, Breakpoint> before = std::exchange(known, {});
        const DebugMap& map = built->map();

        // The functions of the file.
        std::set<uint32_t> functions;
        std::map<const SourceFile*, bool> files;
        for (uint32_t i = 0; i < map.functions.size(); ++i) {
            const SourceFile* file = map.functions[i].file;
            const auto [found, isNew] = files.try_emplace(file, false);
            if (isNew) {
                found->second = file->path() == path || llvm::sys::fs::equivalent(file->path(), path);
            }
            if (found->second) {
                functions.insert(i);
            }
        }
        json::Array result;
        const json::Array* list = given.getArray("breakpoints");
        for (size_t i = 0; list != nullptr && i < list->size(); ++i) {
            const json::Object* one = (*list)[i].getAsObject();
            const auto wanted = static_cast<uint32_t>(one != nullptr ? one->getInteger("line").value_or(0) : 0);
            // The next line with code, if there is none in this one.
            uint32_t line = UINT32_MAX;
            for (const DebugMap::Site& site : map.sites) {
                if (site.canStop && site.place.line >= wanted && functions.contains(site.function)) {
                    line = std::min(line, site.place.line);
                }
            }
            if (line == UINT32_MAX || one == nullptr) {
                result.push_back(json::Object{{"verified", false}, {"line", wanted}, {"message", "There is no code here that runs."}});
                continue;
            }
            Breakpoint breakpoint{.condition = stringIn(*one, "condition"), .message = stringIn(*one, "logMessage")};
            llvm::StringRef(stringIn(*one, "hitCondition")).trim(" =>").getAsInteger(10, breakpoint.wantedHits);
            // A function can be there more than once, for different types.
            std::set<uint32_t> done;
            for (uint32_t site = 0; site < map.sites.size(); ++site) {
                const DebugMap::Site& place = map.sites[site];
                if (place.canStop && place.place.line == line && functions.contains(place.function) && done.insert(place.function).second) {
                    if (const auto old = before.find(site); old != before.end()) {
                        breakpoint.hits = old->second.hits;
                    }
                    known.insert_or_assign(site, breakpoint);
                }
            }
            result.push_back(json::Object{{"verified", true}, {"line", line}});
        }
        if (isRunning && !isWaitingToStart) {
            sendBreakpoints();
        }
        return json::Object{{"breakpoints", std::move(result)}};
    }

    void sendBreakpoints() {
        std::vector<uint32_t> sites;
        for (const auto& [path, all] : breakpoints) {
            for (const auto& [site, breakpoint] : all) {
                sites.push_back(site);
            }
        }
        control.setBreakpoints(sites);
    }

    /// Whether the condition of a breakpoint is true. Also prints its message.
    bool stopsHere(const Event& event) {
        Breakpoint* breakpoint = nullptr;
        for (auto& [path, all] : breakpoints) {
            if (const auto found = all.find(event.frames[0].site); found != all.end()) {
                breakpoint = &found->second;
            }
        }
        if (breakpoint == nullptr) {
            return false; // It was removed in the meantime.
        }
        stop = event; // The variables are looked up in it.
        std::string problem;
        bool isWanted = true;
        if (!breakpoint->condition.empty()) {
            const std::optional<DebugValue> value = values->evaluate(breakpoint->condition, finderIn(0), problem);
            const std::optional<bool> isTrue = value ? values->truth(*value) : std::nullopt;
            if (!isTrue) {
                print(std::format("The condition '{}' could not be checked: {}\n", breakpoint->condition, problem.empty() ? "it is no bool" : problem), "important");
            }
            isWanted = isTrue.value_or(true);
        }
        isWanted = isWanted && ++breakpoint->hits >= breakpoint->wantedHits;
        if (isWanted && !breakpoint->message.empty()) {
            print(fillIn(breakpoint->message) + "\n", "console");
            isWanted = false;
        }
        stop.reset();
        return isWanted;
    }

    /// Replaces each `{expression}` in a message by its value.
    std::string fillIn(const std::string& message) {
        std::string result;
        for (size_t i = 0; i < message.size(); ++i) {
            const size_t end = message[i] == '{' ? message.find('}', i) : std::string::npos;
            if (end == std::string::npos) {
                result += message[i];
                continue;
            }
            std::string problem;
            const std::optional<DebugValue> value = values->evaluate(message.substr(i + 1, end - i - 1), finderIn(0), problem);
            result += value ? values->show(*value) : std::format("({})", problem);
            i = end;
        }
        return result;
    }

    // ------------------------------------------------------------ looking at the program

    json::Object stackTrace(const json::Object& given) {
        const DebugMap& map = built->map();
        json::Array list;
        const auto first = static_cast<size_t>(std::max<int64_t>(given.getInteger("startFrame").value_or(0), 0));
        const auto levels = static_cast<size_t>(std::max<int64_t>(given.getInteger("levels").value_or(0), 0));
        for (size_t i = first; i < stop->frames.size() && (levels == 0 || i < first + levels); ++i) {
            const Control::Frame& frame = stop->frames[i];
            if (frame.function >= map.functions.size() || frame.site >= map.sites.size()) {
                break;
            }
            const DebugMap::Function& function = map.functions[frame.function];
            const LineColumn place = map.sites[frame.site].place;
            std::error_code failure;
            const std::string path = std::filesystem::absolute(function.file->path(), failure).lexically_normal().string();
            // The protocol counts UTF-16 units.
            const std::string_view line = function.file->lineText(place.line).substr(0, place.column - 1);
            int64_t column = 1;
            for (const char letter : line) {
                const auto byte = static_cast<unsigned char>(letter);
                column += (byte & 0xC0) == 0x80 ? 0 : byte >= 0xF0 ? 2 : 1;
            }
            list.push_back(json::Object{{"id", static_cast<int64_t>(i + 1)},
                                        {"name", function.name.empty() ? "inline function" : function.name},
                                        {"source", json::Object{{"name", std::filesystem::path(path).filename().string()}, {"path", sendable(path)}}},
                                        {"line", place.line},
                                        {"column", column}});
        }
        return json::Object{{"stackFrames", std::move(list)}, {"totalFrames", static_cast<int64_t>(stop->frames.size())}};
    }

    int64_t open(Opened what) {
        opened.push_back(std::move(what));
        return static_cast<int64_t>(opened.size());
    }

    /// The value of a variable, by its number in the map.
    DebugValue valueOf(const DebugMap::Variable& variable, size_t frame) {
        uint64_t address = 0;
        control.read(stop->frames[frame].variables + uint64_t{8} * variable.slot, &address, sizeof address);
        return {.type = variable.type, .address = address};
    }

    std::vector<DebugPart> localsOf(size_t frame) {
        const DebugMap& map = built->map();
        std::vector<DebugPart> result;
        if (frame >= stop->frames.size() || stop->frames[frame].site >= map.sites.size()) {
            return result;
        }
        std::set<std::string_view> names;
        for (uint32_t i = map.sites[stop->frames[frame].site].lastVariable; i != DebugMap::none; i = map.variables[i].previous) {
            // The newest one hides others with its name.
            if (names.insert(map.variables[i].name).second) {
                result.push_back({map.variables[i].name, valueOf(map.variables[i], frame)});
            }
        }
        std::ranges::reverse(result);
        return result;
    }

    std::vector<DebugPart> partsOf(int64_t reference) {
        if (reference < 1 || reference > static_cast<int64_t>(opened.size())) {
            return {};
        }
        const Opened what = opened[static_cast<size_t>(reference - 1)];
        switch (what.kind) {
        case Opened::Kind::Locals: return localsOf(what.frame);
        case Opened::Kind::Parts: return values->parts(what.value);
        case Opened::Kind::Globals: break;
        }
        std::vector<DebugPart> result;
        const Module* own = built->program().main != nullptr ? built->program().main->module : nullptr;
        for (size_t i = 0; i < std::min(globals.size(), built->map().globals.size()); ++i) {
            const Global& global = *built->map().globals[i];
            const std::string name = global.module == own ? std::string(global.name) : std::format("{}.{}", global.module->name, global.name);
            result.push_back({name, {.type = global.type, .address = globals[i]}});
        }
        return result;
    }

    FindVariable finderIn(size_t frame) {
        return [this, frame](std::string_view name) -> std::optional<DebugValue> {
            const DebugMap& map = built->map();
            if (frame >= stop->frames.size() || stop->frames[frame].site >= map.sites.size()) {
                return std::nullopt;
            }
            for (uint32_t i = map.sites[stop->frames[frame].site].lastVariable; i != DebugMap::none; i = map.variables[i].previous) {
                if (map.variables[i].name == name) {
                    return valueOf(map.variables[i], frame);
                }
            }
            const Module* own = map.functions[stop->frames[frame].function].module;
            for (size_t i = 0; i < std::min(globals.size(), map.globals.size()); ++i) {
                const Global& global = *map.globals[i];
                // `settings.width` in another module than `app.settings`.
                const size_t dot = name.rfind('.');
                const std::string_view module = dot == std::string_view::npos ? "" : name.substr(0, dot);
                const std::string_view last = std::string_view(global.module->name).substr(global.module->name.rfind('.') + 1);
                if (dot == std::string_view::npos ? global.module == own && global.name == name : last == module && global.name == name.substr(dot + 1)) {
                    return DebugValue{.type = global.type, .address = globals[i]};
                }
            }
            return std::nullopt;
        };
    }

    json::Object describe(const DebugValue& value, llvm::StringRef name) {
        json::Object result{{name, sendable(values->show(value))}, {"type", sendable(value.type != nullptr ? toString(value.type) : "")}, {"variablesReference", 0}};
        const std::vector<DebugPart> parts = values->parts(value);
        if (!parts.empty()) {
            result["variablesReference"] = open({.kind = Opened::Kind::Parts, .value = value});
        }
        return result;
    }

    json::Object setVariable(const json::Object& given, std::string& problem) {
        const std::string name = stringIn(given, "name");
        const int64_t reference = given.getInteger("variablesReference").value_or(0);
        for (const DebugPart& part : partsOf(reference)) {
            if (part.name == name) {
                const size_t frame = opened[static_cast<size_t>(reference - 1)].frame;
                return values->assign(part.value, stringIn(given, "value"), finderIn(frame), problem) ? describe(part.value, "value") : json::Object();
            }
        }
        problem = std::format("there is no '{}'", name);
        return {};
    }
};

} // namespace

int serveDebugger() {
    llvm::consumeError(llvm::errorCodeToError(llvm::sys::ChangeStdinToBinary()));
    llvm::consumeError(llvm::errorCodeToError(llvm::sys::ChangeStdoutToBinary()));
    // Its threads may still wait for messages, so it stays until the process ends.
    static Adapter* const adapter = new Adapter;
    const int result = adapter->run();
    std::fflush(stdout);
    std::_Exit(result);
}

} // namespace crucio
