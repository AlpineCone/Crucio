#include "driver/Files.h"
#include "driver/Project.h"

#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/SHA256.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

namespace crucio {

namespace {

namespace fs = std::filesystem;

/// `1.20.3`, as numbers.
using Version = std::array<unsigned, 3>;

std::optional<Version> parseVersion(std::string_view text) {
    if (text.starts_with('v')) {
        text.remove_prefix(1);
    }
    Version version{};
    const char* at = text.data();
    const char* const end = at + text.size();
    for (size_t i = 0; i < version.size(); ++i) {
        const auto [stop, failure] = std::from_chars(at, end, version[i]);
        if (failure != std::errc()) {
            return std::nullopt;
        }
        at = stop;
        if (at == end) {
            return version;
        }
        if (*at++ != '.') {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

/// What `project.lock` says about one version of a repository.
struct Locked {
    std::string commit;
    std::string hash;
};
using LockKey = std::pair<std::string, std::string>; ///< The address and the version.

constexpr std::string_view lockStart = "# Written by crucio, to get the same packages every time. Keep it with the project.\n";

/// Runs Git, and gives what it prints.
bool runGit(std::vector<std::string> arguments, std::string& output) {
    const llvm::ErrorOr<std::string> git = llvm::sys::findProgramByName("git");
    if (!git) {
        return fail("getting packages needs the program 'git', which was not found");
    }
    llvm::SmallString<128> path;
    if (llvm::sys::fs::createTemporaryFile("crucio-git", "txt", path)) {
        return fail("cannot make a temporary file");
    }
    const llvm::scope_exit cleanup([&] { llvm::sys::fs::remove(path); });
    // Hooks and settings of the user must not change what is in the files.
    arguments.insert(arguments.begin(), {"git", "-c", "core.autocrlf=false", "-c", "core.hooksPath=/dev/null", "-c", "advice.detachedHead=false"});
    const std::vector<llvm::StringRef> command(arguments.begin(), arguments.end());
    const std::optional<llvm::StringRef> redirects[] = {std::nullopt, path.str(), path.str()};
    const int result = llvm::sys::ExecuteAndWait(*git, command, std::nullopt, redirects);
    readSource(std::string(path), output);
    while (output.ends_with('\n')) {
        output.pop_back();
    }
    return result == 0;
}

/// A hash of the names and contents of all files in a folder.
std::optional<std::string> hashOf(const fs::path& folder) {
    std::vector<fs::path> files;
    std::error_code failure;
    for (fs::recursive_directory_iterator at(folder, failure), end; !failure && at != end; at.increment(failure)) {
        if (at->is_symlink(failure) || !at->is_directory(failure)) {
            files.push_back(at->path());
        }
    }
    if (failure) {
        return std::nullopt;
    }
    std::ranges::sort(files, {}, [](const fs::path& path) { return path.generic_string(); });
    llvm::SHA256 hash;
    for (const fs::path& path : files) {
        std::string content;
        if (fs::is_symlink(path, failure)) {
            content = "-> " + fs::read_symlink(path, failure).generic_string();
        } else {
            std::ifstream stream(path, std::ios::binary);
            content.assign(std::istreambuf_iterator<char>(stream), {});
            if (!stream && !stream.eof()) {
                return std::nullopt;
            }
        }
        // The sizes keep apart where a name or a file ends.
        const std::string name = path.lexically_relative(folder).generic_string();
        hash.update(std::format("{}:{}\n{}:", name.size(), name, content.size()));
        hash.update(content);
    }
    return llvm::toHex(hash.final(), true);
}

/// Works out which version of each package is used, and where it is.
class Resolver {
public:
    Resolver(const TargetOptions& target, ProjectGraph& graph) : target(target), graph(graph), folder(graph.project.folder) {}

    bool run() {
        readLock();
        // A newer version of one package can need others, so this starts again
        // until nothing changes.
        do {
            hasChanged = false;
            reached.clear();
            if (!visit(graph.project, folder)) {
                return false;
            }
        } while (hasChanged);
        return build() && writeLock();
    }

private:
    const TargetOptions& target;
    ProjectGraph& graph;
    fs::path folder;
    std::map<LockKey, Locked> lock;
    bool hasChanged = false;

    struct Wanted {
        std::string version; ///< The highest that something asks for.
        std::string asker;
    };
    std::map<std::string, Wanted> versions; ///< By the address of the repository.
    std::map<std::string, Project> projects; ///< By the folder.
    std::set<std::string> reached;
    std::set<LockKey> verified; ///< Those that were read, also if only to find out that a newer one is needed.

    /// Where a dependency is, after getting it if that is needed.
    std::optional<fs::path> locate(const ProjectDependency& dependency, const std::string& asker) {
        if (dependency.git.empty()) {
            std::error_code failure;
            const fs::path place = fs::absolute(dependency.path, failure).lexically_normal();
            return place.has_filename() ? place : place.parent_path();
        }
        const std::optional<Version> version = parseVersion(dependency.version);
        if (!version) {
            fail(std::format("the version of '{}' has to look like '1.2.0', and not '{}'", dependency.name, dependency.version));
            return std::nullopt;
        }
        const auto [found, isNew] = versions.try_emplace(dependency.git, Wanted{dependency.version, asker});
        if (!isNew) {
            const Version known = *parseVersion(found->second.version);
            if (known[0] != (*version)[0]) {
                fail(std::format("'{}' needs version {} of '{}', but '{}' needs {}; versions with different first numbers do not mix",
                                 found->second.asker, found->second.version, dependency.git, asker, dependency.version));
                return std::nullopt;
            }
            if (*version > known) {
                found->second = {dependency.version, asker};
                hasChanged = true;
            }
        }
        return fetch(dependency.git, found->second.version);
    }

    std::optional<fs::path> fetch(const std::string& address, const std::string& version) {
        const LockKey key{address, version};
        // The name of the folder is for people, and the hash tells addresses apart.
        std::string name = fs::path(address).stem().string();
        std::erase_if(name, [](unsigned char c) { return !llvm::isAlnum(static_cast<char>(c)) && c != '-' && c != '_'; });
        const std::string id = llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(address + "\n" + version)), true).substr(0, 12);
        const fs::path place = folder / "build" / "packages" / std::format("{}-{}-{}", name, version, id);
        if (verified.contains(key)) {
            return place;
        }
        std::error_code failure;
        const bool isThere = fs::is_directory(place, failure);
        std::string commit;
        if (!isThere && !clone(address, version, place, commit)) {
            return std::nullopt;
        }
        const std::optional<std::string> hash = hashOf(place);
        if (!hash) {
            fail("cannot read '" + place.string() + "'");
            return std::nullopt;
        }
        const auto known = lock.find(key);
        if (known == lock.end()) {
            if (isThere) {
                // Nothing says what this should be, so it is fetched again.
                fs::remove_all(place, failure);
                return fetch(address, version);
            }
            lock[key] = {commit, *hash};
        } else if (known->second.hash != *hash) {
            fail(std::format("version {} of '{}' is not what 'project.lock' says: {}", version, address,
                             isThere ? "its files in '" + place.string() + "' were changed; delete that folder to get them again"
                                     : "it was commit " + known->second.commit + " and now is " + commit));
            if (!isThere) {
                fs::remove_all(place, failure);
            }
            return std::nullopt;
        }
        verified.insert(key);
        return place;
    }

    bool clone(const std::string& address, const std::string& version, const fs::path& place, std::string& commit) {
        std::cerr << "getting version " << version << " of " << address << "\n";
        std::error_code failure;
        fs::create_directories(place.parent_path(), failure);
        // Under another name until it is complete.
        const fs::path unfinished = place.string() + ".unfinished";
        std::string first;
        std::string output;
        const std::string plain = version.starts_with('v') ? version.substr(1) : version;
        for (const std::string& tag : {plain, "v" + plain}) {
            fs::remove_all(unfinished, failure);
            if (runGit({"clone", "--quiet", "--depth", "1", "--branch", tag, "--", address, unfinished.string()}, output)) {
                first.clear();
                break;
            }
            first = first.empty() ? output : first;
        }
        if (!first.empty() || !fs::is_directory(unfinished, failure)) {
            fs::remove_all(unfinished, failure);
            return fail(std::format("cannot get version {} of '{}'\n{}", version, address, first));
        }
        if (!runGit({"-C", unfinished.string(), "rev-parse", "HEAD"}, commit)) {
            return fail("cannot read the repository of '" + address + "'\n" + commit);
        }
        // Git marks its files as read-only, which keeps Windows from deleting them.
        for (fs::recursive_directory_iterator at(unfinished / ".git", failure), end; !failure && at != end; at.increment(failure)) {
            std::error_code ignored;
            fs::permissions(at->path(), fs::perms::owner_write, fs::perm_options::add, ignored);
        }
        fs::remove_all(unfinished / ".git", failure);
        fs::rename(unfinished, place, failure);
        return !failure || fail("cannot write '" + place.string() + "': " + failure.message());
    }

    bool visit(const Project& project, const fs::path& place) {
        if (!reached.insert(place.generic_string()).second) {
            return true;
        }
        for (const ProjectDependency& dependency : project.dependencies) {
            const std::optional<fs::path> found = locate(dependency, project.name);
            if (!found) {
                return false;
            }
            const auto [known, isNew] = projects.try_emplace(found->generic_string());
            if (isNew) {
                std::error_code failure;
                if (!fs::is_regular_file(*found / "project.cru", failure)) {
                    return fail(std::format("the package '{}' has no file '{}'", dependency.name, (*found / "project.cru").generic_string()));
                }
                if (!readProject(*found, target, known->second)) {
                    return false;
                }
            }
            if (!visit(known->second, *found)) {
                return false;
            }
        }
        return true;
    }

    /// Makes the packages, now that all versions are known.
    bool build() {
        std::map<std::string, Package*> made;
        std::set<std::string> names;
        const std::function<Package*(const Project&, const fs::path&)> add = [&](const Project& project, const fs::path& place) -> Package* {
            if (const auto known = made.find(place.generic_string()); known != made.end()) {
                return known->second;
            }
            Package& package = graph.packages.emplace_back();
            made[place.generic_string()] = &package;
            package.folder = project.sourceFolder;
            package.mainModule = project.name;
            if (graph.packages.size() > 1) {
                package.name = project.name;
                for (int i = 2; !names.insert(package.name).second; ++i) {
                    package.name = std::format("{}{}", project.name, i);
                }
            }
            const auto append = [](std::vector<std::string>& all, const std::vector<std::string>& more) {
                std::ranges::copy_if(more, std::back_inserter(all), [&](const std::string& one) { return !std::ranges::contains(all, one); });
            };
            if (graph.packages.size() > 1) {
                graph.packageFiles.insert(project.files.begin(), project.files.end());
            }
            append(graph.files, project.files);
            append(graph.includeFolders, project.includeFolders);
            append(graph.definitions, project.definitions);
            graph.loadsLibraries |= project.loadsLibraries;
            for (const ProjectDependency& dependency : project.dependencies) {
                const std::optional<fs::path> found = locate(dependency, project.name);
                if (!found) {
                    return nullptr;
                }
                Package* const added = add(projects.at(found->generic_string()), *found);
                if (added == nullptr) {
                    return nullptr;
                }
                package.dependencies[dependency.name] = added;
            }
            append(graph.libraries, project.libraries);
            append(graph.frameworks, project.frameworks);
            return &package;
        };
        return add(graph.project, folder) != nullptr;
    }

    // ------------------------------------------------------------ project.lock

    void readLock() {
        std::string text;
        readSource((folder / "project.lock").string(), text);
        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line);) {
            std::istringstream words(line);
            std::string address;
            std::string version;
            Locked locked;
            if (!line.starts_with('#') && words >> address >> version >> locked.commit >> locked.hash) {
                lock[{address, version}] = locked;
            }
        }
    }

    bool writeLock() const {
        std::string text(lockStart);
        for (const LockKey& key : verified) {
            const Locked& locked = lock.at(key);
            text += std::format("{} {} {} {}\n", key.first, key.second, locked.commit, locked.hash);
        }
        const fs::path path = folder / "project.lock";
        std::string old;
        readSource(path.string(), old);
        std::error_code failure;
        if (verified.empty() ? !fs::exists(path, failure) : old == text) {
            return true;
        }
        std::ofstream stream(path, std::ios::binary);
        stream << text;
        return stream.good() || fail("cannot write '" + path.string() + "'");
    }
};

} // namespace

bool loadProject(const fs::path& folder, const TargetOptions& target, ProjectGraph& graph) {
    return readProject(folder, target, graph.project) && Resolver(target, graph).run();
}

} // namespace crucio
