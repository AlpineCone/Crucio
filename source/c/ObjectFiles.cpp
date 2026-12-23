#include "c/ObjectFiles.h"

#include "c/Compile.h"

#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Chrono.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Threading.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Support/thread.h>
#include <llvm/Support/xxhash.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>

namespace crucio {

namespace {

/// Changes whenever the files in the folder mean something else.
constexpr llvm::StringRef format = "1";

/// How long results stay that nobody uses.
constexpr std::chrono::hours keptFor = std::chrono::days(30);

/// From how many files on the user should know why this takes a while.
constexpr size_t manyFiles = 20;

std::string hashOf(llvm::StringRef text) {
    const llvm::XXH128_hash_t hash = llvm::xxh3_128bits(llvm::arrayRefFromStringRef(text));
    return llvm::utohexstr(hash.high64, true, 16) + llvm::utohexstr(hash.low64, true, 16);
}

/// What makes this compiler different from others, without reading all of it.
std::string compilerId() {
    static int anchor = 0;
    llvm::sys::fs::file_status status;
    if (llvm::sys::fs::status(llvm::sys::fs::getMainExecutable("crucio", &anchor), status)) {
        return {};
    }
    return std::to_string(status.getSize()) + " " + std::to_string(status.getLastModificationTime().time_since_epoch().count());
}

/// Where the results are. Gives an empty text if no such folder can be made.
std::string findFolder() {
    llvm::SmallString<128> folder;
    if (llvm::sys::path::cache_directory(folder)) {
        llvm::sys::path::append(folder, "crucio", "objects");
        if (!llvm::sys::fs::create_directories(folder)) {
            return std::string(folder);
        }
    }
    folder.clear();
    llvm::sys::path::system_temp_directory(false, folder);
    llvm::sys::path::append(folder, "crucio", "objects");
    return llvm::sys::fs::create_directories(folder) ? std::string() : std::string(folder);
}

/// Works out the hashes of files, each of them only once.
class Hashes {
public:
    /// Gives nothing if the file cannot be read, or if its result depends on the time.
    std::optional<std::string> of(const std::string& path) {
        {
            const std::scoped_lock guard(lock);
            if (const auto found = known.find(path); found != known.end()) {
                return found->second;
            }
        }
        std::optional<std::string> hash;
        if (const auto file = llvm::MemoryBuffer::getFile(path, false, false)) {
            const llvm::StringRef text = (*file)->getBuffer();
            if (!text.contains("__DATE__") && !text.contains("__TIME__")) {
                hash = hashOf(text);
            }
        }
        const std::scoped_lock guard(lock);
        return known.emplace(path, hash).first->second;
    }

private:
    std::mutex lock;
    std::map<std::string, std::optional<std::string>> known;
};

/// Compiles one file after the other, and finds what is there already. Many
/// threads use the same one.
///
/// Each source has a file whose name is a hash of how it is compiled. It says
/// which object file was the result, which files went into it with their hashes,
/// and what the compiler had to say.
class Keeper {
public:
    Keeper(std::string folder, const COptions& options, const TargetOptions& target)
        : folder(std::move(folder)), options(options), target(target) {
        common = format.str() + "\n" + compilerId() + "\n";
        for (const std::string& argument : commandForC(options, target)) {
            common += argument + "\n";
        }
        // Clang and what it knows about Visual Studio read these.
        for (const char* name : {"CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "INCLUDE", "MACOSX_DEPLOYMENT_TARGET"}) {
            const char* const value = std::getenv(name);
            common += std::string(value != nullptr ? value : "") + "\n";
        }
        llvm::SmallString<128> current;
        llvm::sys::fs::current_path(current);
        common += current.str().str() + "\n"; // Debug information has it.
    }

    bool compile(const std::string& source, bool isQuiet, std::string& object, std::string& messages) {
        const std::string record = folder + "/" + hashOf(common + (isQuiet ? "quiet\n" : "\n") + source) + ".txt";
        if (find(record, object, messages)) {
            return true;
        }
        messages.clear();
        if (++compiled == manyFiles) { // Counted by all threads together.
            llvm::errs() << "compiling C files, which are kept for the next time\n";
        }
        llvm::SmallString<128> unfinished;
        if (const std::error_code failure = llvm::sys::fs::createUniqueFile(folder + "/unfinished-%%%%%%%%", unfinished)) {
            messages = "cannot write to '" + folder + "': " + failure.message() + "\n";
            return false;
        }
        const llvm::scope_exit cleanup([&] { llvm::sys::fs::remove(unfinished); });
        const llvm::sys::TimePoint<> start = std::chrono::system_clock::now();
        std::vector<std::string> readFiles;
        if (!compileC(source, isQuiet, options, target, std::string(unfinished), messages, readFiles)) {
            return false;
        }
        const auto made = llvm::MemoryBuffer::getFile(unfinished, false, false);
        if (!made) {
            messages += "cannot read '" + std::string(unfinished) + "'\n";
            return false;
        }
        const std::string name = hashOf((*made)->getBuffer()) + ".o";
        object = folder + "/" + name;
        // The same content may be there already, and then a linker may be reading it.
        if (!llvm::sys::fs::exists(object)) {
            if (const std::error_code failure = llvm::sys::fs::rename(unfinished, object); failure && !llvm::sys::fs::exists(object)) {
                messages += "cannot write '" + object + "': " + failure.message() + "\n";
                return false;
            }
        }
        write(record, name, readFiles, start, messages);
        return true;
    }

    /// Removes what nobody used for a long time.
    void cleanUp() const {
        if (compiled == 0) {
            return;
        }
        const auto oldest = std::filesystem::file_time_type::clock::now() - keptFor;
        std::error_code failure;
        for (std::filesystem::directory_iterator at(folder, failure), end; !failure && at != end; at.increment(failure)) {
            std::error_code ignored;
            if (const auto time = at->last_write_time(ignored); !ignored && time < oldest) {
                std::filesystem::remove(at->path(), ignored);
            }
        }
    }

private:
    std::string folder;
    const COptions& options;
    const TargetOptions& target;
    std::string common; ///< What decides about the results of all files.
    Hashes hashes;
    std::atomic<size_t> compiled = 0;

    /// Whether the result of an earlier time still is the right one.
    bool find(const std::string& record, std::string& object, std::string& messages) {
        const auto file = llvm::MemoryBuffer::getFile(record, false, false);
        if (!file) {
            return false;
        }
        auto [name, rest] = (*file)->getBuffer().split('\n');
        while (!rest.starts_with("\n")) {
            llvm::StringRef line;
            std::tie(line, rest) = rest.split('\n');
            const auto [hash, path] = line.split(' ');
            if (path.empty() || hashes.of(path.str()) != hash.str()) {
                return false;
            }
        }
        object = folder + "/" + name.str();
        if (!llvm::sys::fs::exists(object)) {
            return false;
        }
        messages = rest.drop_front().str();
        markAsUsed(record);
        markAsUsed(object);
        return true;
    }

    static void markAsUsed(const std::string& path) {
        std::error_code failure;
        const auto now = std::filesystem::file_time_type::clock::now();
        if (const auto time = std::filesystem::last_write_time(path, failure); !failure && now - time > std::chrono::days(1)) {
            std::filesystem::last_write_time(path, now, failure);
        }
    }

    /// Without a record, the file is compiled again the next time, so a problem here does not matter.
    void write(const std::string& record, const std::string& name, const std::vector<std::string>& readFiles,
               llvm::sys::TimePoint<> start, const std::string& messages) {
        std::string text = name + "\n";
        for (const std::string& path : readFiles) {
            if (llvm::StringRef(path).starts_with(virtualFolder)) {
                continue; // These belong to the compiler.
            }
            llvm::sys::fs::file_status status;
            const std::optional<std::string> hash = hashes.of(path);
            // Of a file that changed meanwhile, nobody knows which content was compiled.
            if (!hash || path.find('\n') != std::string::npos || llvm::sys::fs::status(path, status) || status.getLastModificationTime() >= start) {
                return;
            }
            text += *hash + " " + path + "\n";
        }
        text += "\n" + messages;
        llvm::consumeError(llvm::writeToOutput(record, [&](llvm::raw_ostream& stream) {
            stream << text;
            return llvm::Error::success();
        }));
    }
};

} // namespace

bool compileSources(const std::vector<std::string>& sources, const std::set<std::string>& quiet, const COptions& options,
                    const TargetOptions& target, std::vector<std::string>& objects, std::string& messages) {
    if (sources.empty()) {
        return true;
    }
    const std::string folder = findFolder();
    if (folder.empty()) {
        messages = "there is no folder for object files\n";
        return false;
    }
    Keeper keeper(folder, options, target);
    objects.assign(sources.size(), "");
    std::vector<std::string> said(sources.size());
    std::atomic<size_t> next = 0;
    std::atomic<bool> isGood = true;
    const auto work = [&] {
        for (size_t i = next++; i < sources.size() && isGood; i = next++) {
            if (!keeper.compile(sources[i], quiet.contains(sources[i]), objects[i], said[i])) {
                said[i] += "crucio: '" + sources[i] + "' could not be compiled\n";
                isGood = false;
            }
        }
    };
    std::vector<llvm::thread> threads;
    const size_t count = std::min<size_t>(llvm::hardware_concurrency().compute_thread_count(), sources.size());
    for (size_t i = 1; i < count; ++i) {
        // The default is too small for Clang on some systems.
        threads.emplace_back(std::optional<unsigned>(8u << 20), work);
    }
    work();
    for (llvm::thread& thread : threads) {
        thread.join();
    }
    for (const std::string& text : said) {
        messages += text;
    }
    keeper.cleanUp();
    return isGood;
}

} // namespace crucio
