#include "server/LanguageServer.h"

#include "server/Answers.h"
#include "server/Messages.h"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Program.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
#include <thread>

namespace crucio {

namespace {

namespace json = llvm::json;

/// How long the user has to stop writing before the whole program is checked.
constexpr std::chrono::milliseconds quietTime{150};

void send(json::Object message) {
    message["jsonrpc"] = "2.0";
    sendMessage(std::move(message));
}

/// The messages that were read and not handled yet. Another thread reads them,
/// so that this one knows whether an answer is still wanted.
class Inbox {
public:
    void read() {
        std::string content;
        while (readMessage(content)) {
            llvm::Expected<json::Value> message = json::parse(content);
            if (!message) {
                llvm::consumeError(message.takeError());
                continue;
            }
            json::Object* object = message->getAsObject();
            if (object == nullptr) {
                continue;
            }
            const std::lock_guard lock(mutex);
            if (object->getString("method") == llvm::StringRef("$/cancelRequest")) {
                const json::Object* parameters = object->getObject("params");
                const json::Value* id = parameters != nullptr ? parameters->get("id") : nullptr;
                if (id != nullptr) {
                    cancelled.push_back(*id);
                }
                continue;
            }
            messages.push_back(std::move(*object));
            changed.notify_one();
        }
        const std::lock_guard lock(mutex);
        isClosed = true;
        changed.notify_one();
    }

    /// Waits for the next message, or for `patience` to be over.
    enum class Result { Message, Quiet, Closed };
    Result next(json::Object& message, bool isPatient) {
        std::unique_lock lock(mutex);
        const auto isReady = [this] { return !messages.empty() || isClosed; };
        if (isPatient) {
            changed.wait(lock, isReady);
        } else if (!changed.wait_for(lock, quietTime, isReady)) {
            return Result::Quiet;
        }
        if (messages.empty()) {
            return Result::Closed;
        }
        message = std::move(messages.front());
        messages.pop_front();
        return Result::Message;
    }

    /// Whether the editor does not want this answer any more.
    bool isCancelled(const json::Value& id) {
        const std::lock_guard lock(mutex);
        const auto found = std::ranges::find(cancelled, id);
        if (found == cancelled.end()) {
            return false;
        }
        cancelled.erase(found);
        return true;
    }

private:
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<json::Object> messages;
    std::vector<json::Value> cancelled;
    bool isClosed = false;
};

EditorPosition positionIn(const json::Object* object) {
    EditorPosition result;
    if (object != nullptr) {
        result.line = static_cast<uint32_t>(std::clamp<int64_t>(object->getInteger("line").value_or(0), 0, UINT32_MAX - 1));
        result.column = static_cast<uint32_t>(std::clamp<int64_t>(object->getInteger("character").value_or(0), 0, UINT32_MAX - 1));
    }
    return result;
}

class Server {
public:
    /// Handles one message. Returns false after the last one.
    bool handle(const json::Object& message) {
        const std::string method = message.getString("method").value_or("").str();
        const json::Value* id = message.get("id");
        const json::Object none;
        const json::Object* given = message.getObject("params");
        const json::Object& parameters = given != nullptr ? *given : none;
        if (method.empty()) {
            return true; // An answer, and nothing was asked.
        }
        if (method == "exit") {
            return false;
        }
        if (id == nullptr) {
            notice(method, parameters);
            return true;
        }
        json::Object reply{{"id", *id}};
        std::string problem;
        int code = -32803;
        if (inbox.isCancelled(*id)) {
            problem = "cancelled";
            code = -32800;
        }
        json::Value result = problem.empty() ? answer(method, parameters, problem, code) : json::Value(nullptr);
        if (problem.empty()) {
            reply["result"] = std::move(result);
        } else {
            reply["error"] = json::Object{{"code", code}, {"message", json::fixUTF8(problem)}};
        }
        send(std::move(reply));
        return true;
    }

    int run() {
        // The input may never end, so nothing waits for this thread.
        std::thread([this] { inbox.read(); }).detach();
        json::Object message;
        while (true) {
            switch (inbox.next(message, !hasChanges)) {
            case Inbox::Result::Closed: return wasShutDown ? 0 : 1;
            case Inbox::Result::Quiet: publish(); break;
            case Inbox::Result::Message:
                if (!handle(message)) {
                    return wasShutDown ? 0 : 1;
                }
                break;
            }
        }
    }

private:
    Inbox inbox;
    Workspace workspace;
    Answers answers{workspace};
    bool hasChanges = false; ///< Whether there may be other problems than those that were sent.
    std::map<std::string, json::Array> shown; ///< The problems that the editor has, by path.
    bool wasShutDown = false;

    static std::string pathIn(const json::Object& parameters) {
        const json::Object* document = parameters.getObject("textDocument");
        return pathOfAddress(document != nullptr ? document->getString("uri").value_or("").str() : "");
    }

    void notice(const std::string& method, const json::Object& parameters) {
        const std::string path = pathIn(parameters);
        if (method == "textDocument/didOpen") {
            const json::Object* document = parameters.getObject("textDocument");
            workspace.open(path, document != nullptr ? document->getString("text").value_or("").str() : "");
            hasChanges = true;
        } else if (method == "textDocument/didChange") {
            const json::Array* changes = parameters.getArray("contentChanges");
            std::string text = workspace.textOf(path).value_or("");
            for (const json::Value& each : changes != nullptr ? *changes : json::Array()) {
                if (const json::Object* change = each.getAsObject()) {
                    text = changedText(path, std::move(text), *change);
                }
            }
            workspace.open(path, std::move(text));
            hasChanges = true;
        } else if (method == "textDocument/didClose") {
            workspace.close(path);
            if (shown.erase(path) != 0) {
                publish(path, {});
            }
            hasChanges = true;
        } else if (method == "textDocument/didSave" || method == "workspace/didChangeWatchedFiles") {
            workspace.forget();
            hasChanges = true;
        } else if (method == "initialized") {
            hasChanges = true; // Of the folders.
        } else if (method == "workspace/didChangeWorkspaceFolders") {
            const json::Object* event = parameters.getObject("event");
            for (const std::string& folder : foldersIn(event != nullptr ? event->getArray("added") : nullptr)) {
                workspace.addFolder(folder);
            }
            for (const std::string& folder : foldersIn(event != nullptr ? event->getArray("removed") : nullptr)) {
                workspace.removeFolder(folder);
            }
            hasChanges = true;
        }
    }

    static std::vector<std::string> foldersIn(const json::Array* list) {
        std::vector<std::string> result;
        for (const json::Value& each : list != nullptr ? *list : json::Array()) {
            const json::Object* folder = each.getAsObject();
            std::string path = pathOfAddress(folder != nullptr ? folder->getString("uri").value_or("").str() : "");
            while (path.size() > 1 && path.ends_with('/')) {
                path.pop_back();
            }
            if (!path.empty()) {
                result.push_back(std::move(path));
            }
        }
        return result;
    }

    std::string changedText(const std::string& path, std::string text, const json::Object& change) const {
        const std::string added = change.getString("text").value_or("").str();
        const json::Object* range = change.getObject("range");
        if (range == nullptr) {
            return added;
        }
        const SourceFile file(path, text);
        const uint32_t begin = workspace.offsetOf(file, positionIn(range->getObject("start")));
        const uint32_t end = std::max(begin, workspace.offsetOf(file, positionIn(range->getObject("end"))));
        return text.replace(begin, end - begin, added);
    }

    static void publish(const std::string& path, json::Array list) {
        send(json::Object{{"method", "textDocument/publishDiagnostics"}, {"params", json::Object{{"uri", addressOf(path)}, {"diagnostics", std::move(list)}}}});
    }

    /// Sends the problems of all files where they are not the same as before.
    void publish() {
        // A change in one file can break any other one.
        std::map<std::string, json::Array> now = answers.problems();
        hasChanges = false;
        for (const auto& [path, list] : shown) {
            if (!list.empty() && !now.contains(path)) {
                publish(path, {});
            }
        }
        for (const auto& [path, list] : now) {
            const auto before = shown.find(path);
            if (before == shown.end() ? !list.empty() || workspace.isOpen(path) : before->second != list) {
                publish(path, list);
            }
        }
        shown = std::move(now);
    }

    json::Value answer(const std::string& method, const json::Object& parameters, std::string& problem, int& code) {
        if (method == "initialize") {
            return initialize(parameters);
        }
        if (method == "shutdown") {
            wasShutDown = true;
            return nullptr;
        }
        if (method == "workspace/symbol") {
            return answers.symbolsOfAll(parameters.getString("query").value_or("").str());
        }
        if (method == "completionItem/resolve") {
            return answers.details(parameters);
        }
        if (method == "crucio/explain") { // Only the editor that comes with Crucio asks this.
            return answers.explain(parameters.getInteger("link").value_or(0));
        }
        const std::string path = pathIn(parameters);
        const EditorPosition position = positionIn(parameters.getObject("position"));
        const json::Object* range = parameters.getObject("range");
        const EditorPosition start = positionIn(range != nullptr ? range->getObject("start") : nullptr);
        const EditorPosition end = positionIn(range != nullptr ? range->getObject("end") : nullptr);
        const std::pair<std::string_view, std::function<json::Value()>> known[] = {
            {"hover", [&] { return answers.hover(path, position); }},
            {"definition", [&] { return answers.definition(path, position); }},
            {"declaration", [&] { return answers.definition(path, position); }},
            {"typeDefinition", [&] { return answers.typeDefinition(path, position); }},
            {"implementation", [&] { return answers.implementations(path, position); }},
            {"references", [&] {
                 const json::Object* context = parameters.getObject("context");
                 return answers.references(path, position, context == nullptr || context->getBoolean("includeDeclaration").value_or(true));
             }},
            {"documentHighlight", [&] { return answers.highlights(path, position); }},
            {"prepareRename", [&] { return answers.prepareRename(path, position); }},
            {"rename", [&] { return answers.rename(path, position, parameters.getString("newName").value_or("").str(), problem); }},
            {"documentSymbol", [&] { return answers.symbols(path); }},
            {"foldingRange", [&] { return answers.foldings(path); }},
            {"selectionRange", [&] {
                 std::vector<EditorPosition> positions;
                 const json::Array* list = parameters.getArray("positions");
                 for (const json::Value& each : list != nullptr ? *list : json::Array()) {
                     positions.push_back(positionIn(each.getAsObject()));
                 }
                 return answers.selections(path, positions);
             }},
            {"semanticTokens/full", [&] { return answers.colors(path); }},
            {"inlayHint", [&] { return answers.typeHints(path, start, end); }},
            {"formatting", [&] { return answers.formatting(path); }},
            {"signatureHelp", [&] { return answers.signature(path, position); }},
            {"codeAction", [&] { return answers.fixes(path, start, end); }},
            {"completion", [&] { return answers.suggestions(path, position); }},
        };
        for (const auto& [name, make] : known) {
            if (method == "textDocument/" + std::string(name)) {
                return make();
            }
        }
        problem = "the server does not know '" + method + "'";
        code = -32601;
        return nullptr;
    }

    json::Value initialize(const json::Object& parameters) {
        const json::Object* abilities = parameters.getObject("capabilities");
        const json::Object* general = abilities != nullptr ? abilities->getObject("general") : nullptr;
        const json::Array* encodings = general != nullptr ? general->getArray("positionEncodings") : nullptr;
        workspace.countsInBytes = encodings != nullptr && !encodings->empty() && encodings->front() == json::Value("utf-8");
        for (const std::string& folder : foldersIn(parameters.getArray("workspaceFolders"))) {
            workspace.addFolder(folder);
        }
        json::Object able{
            {"positionEncoding", workspace.countsInBytes ? "utf-8" : "utf-16"},
            {"textDocumentSync", json::Object{{"openClose", true}, {"change", 2}, {"save", true}}},
            {"hoverProvider", true},
            {"definitionProvider", true},
            {"declarationProvider", true},
            {"typeDefinitionProvider", true},
            {"implementationProvider", true},
            {"referencesProvider", true},
            {"documentHighlightProvider", true},
            {"documentSymbolProvider", true},
            {"workspaceSymbolProvider", true},
            {"workspace", json::Object{{"workspaceFolders", json::Object{{"supported", true}, {"changeNotifications", true}}}}},
            {"foldingRangeProvider", true},
            {"selectionRangeProvider", true},
            {"inlayHintProvider", true},
            {"documentFormattingProvider", true},
            {"renameProvider", json::Object{{"prepareProvider", true}}},
            {"codeActionProvider", json::Object{{"codeActionKinds", json::Array{"quickfix"}}}},
            {"signatureHelpProvider", json::Object{{"triggerCharacters", json::Array{"(", ","}}}},
            {"completionProvider", json::Object{{"triggerCharacters", json::Array{".", "@"}}, {"resolveProvider", true}}},
            {"semanticTokensProvider", json::Object{{"legend", json::Object{{"tokenTypes", Answers::colorNames()}, {"tokenModifiers", json::Array{"readonly"}}}},
                                                    {"full", true}}},
        };
        return json::Object{{"capabilities", std::move(able)}, {"serverInfo", json::Object{{"name", "crucio"}}}};
    }
};

} // namespace

int serveEditor() {
    // Windows would change the ends of lines.
    llvm::consumeError(llvm::errorCodeToError(llvm::sys::ChangeStdinToBinary()));
    llvm::consumeError(llvm::errorCodeToError(llvm::sys::ChangeStdoutToBinary()));
    static Server server; // The thread that reads may still use it at the end.
    const int code = server.run();
    std::fflush(stdout);
    std::_Exit(code);
}

} // namespace crucio
