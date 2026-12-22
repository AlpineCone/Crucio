#include "driver/Files.h"
#include "syntax/Parser.h"
#include "text/Diagnostics.h"

#ifdef CRUCIO_HAS_BACKEND
#include "driver/Build.h"
#include "semantic/Checker.h"
#endif

#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace crucio;

constexpr std::string_view usage =
    "usage: crucio <command> [options] <files>\n"
    "\n"
#ifdef CRUCIO_HAS_BACKEND
    "  build <file>     build a program\n"
    "  run <file> ...   build a program and run it with the arguments after it\n"
    "  check <files>    report errors without building\n"
#else
    "  check <files>    report syntax errors\n"
#endif
    "  tree <files>     print the syntax tree, for debugging the compiler\n"
    "  help             show this text\n"
    "\n"
#ifdef CRUCIO_HAS_BACKEND
    "options for build and run:\n"
    "  --mode <mode>    debug (the default), release-safe or release-fast\n"
    "\n"
    "options for build:\n"
    "  -o <path>        where to write the output\n"
    "  --kind <kind>    executable (the default) or object\n"
    "  --target <name>  system to build for, such as aarch64-linux-gnu\n"
    "  --sysroot <dir>  where the C library of that system is\n"
    "  -l<name>         link with a C library\n"
    "  --emit-llvm      write LLVM code instead\n"
    "\n"
#endif
    "options for check and tree:\n"
    "  --statements     treat each file as the inside of a function\n";

int run(const std::vector<std::string>& arguments) {
    const std::string command = arguments.empty() ? "help" : arguments[0];
    if (command == "help" || command == "--help") {
        std::cout << usage;
        return 0;
    }
#ifdef CRUCIO_HAS_BACKEND
    if (command == "build" || command == "run") {
        return build({arguments.begin() + 1, arguments.end()}, command == "run");
    }
#endif
    if (command != "check" && command != "tree") {
        std::cerr << "crucio: unknown command '" << command << "'\n\n" << usage;
        return 2;
    }

    ParseMode mode = ParseMode::File;
    std::vector<std::string> paths;
    for (size_t i = 1; i < arguments.size(); ++i) {
        if (arguments[i] == "--statements") {
            mode = ParseMode::Statements;
        } else if (arguments[i].starts_with("-")) {
            std::cerr << "crucio: unknown option '" << arguments[i] << "'\n";
            return 2;
        } else {
            paths.push_back(arguments[i]);
        }
    }
    if (paths.empty()) {
        std::cerr << "crucio: no files given\n";
        return 2;
    }

    bool failed = false;
    for (const std::string& path : paths) {
#ifdef CRUCIO_HAS_BACKEND
        if (command == "check" && mode == ParseMode::File) {
            ModuleSet set;
            if (!loadModules(path, readSource, set)) {
                std::cerr << "crucio: cannot read '" << path << "'\n";
                failed = true;
                continue;
            }
            Program program(64);
            if (!set.hasSyntaxErrors()) {
                check(set, program);
            }
            std::cerr << set.render();
            failed |= set.hasErrors();
            continue;
        }
#endif
        std::string text;
        if (!readSource(path, text)) {
            std::cerr << "crucio: cannot read '" << path << "'\n";
            failed = true;
            continue;
        }
        const SourceFile file(path, std::move(text));
        Diagnostics diagnostics;
        SyntaxTree tree;
        parse(file, diagnostics, tree, mode);
        std::cerr << diagnostics.render(file);
        failed |= diagnostics.hasErrors();
        if (command == "tree") {
            std::cout << dump(tree);
        }
    }
    return failed ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    return run({argv + 1, argv + argc});
}
