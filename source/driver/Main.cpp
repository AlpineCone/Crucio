#include "driver/Files.h"
#include "driver/Format.h"
#include "syntax/Parser.h"
#include "text/Diagnostics.h"

#ifdef CRUCIO_HAS_BACKEND
#include "debugger/Adapter.h"
#include "driver/Build.h"
#include "driver/Documentation.h"
#include "server/LanguageServer.h"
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
    "in a folder with a project.cru:\n"
    "  build [names]    build the project, or only the outputs with these names\n"
    "  run [name] ...   build a program of the project and run it with the arguments\n"
    "  test [x]         run the tests of the project, or only those with x in their name\n"
    "  check            report errors without building\n"
    "  doc              write pages with the documentation of the project\n"
    "  create <folder>  make a new project. With --kind static-library or shared-library, a library\n"
    "\n"
    "with files:\n"
    "  build <files>    build a program from one Crucio file, C and C++ files and libraries\n"
    "  run <files> ...  build a program and run it with the arguments after the Crucio file\n"
    "  test <file> [x]  run the tests in a program, or only those with x in their name\n"
    "  check <files>    report errors without building\n"
    "  doc <file>       write pages with the documentation of a file and what it imports.\n"
    "                   With --library, that of the standard library. -o names the folder\n"
#else
    "  check <files>    report syntax errors\n"
#endif
    "  format [files]   put files and those in folders into the usual style; without any, those here.\n"
    "                   With --check, only list them. With -, read one and print the result.\n"
    "                   With --same-line-braces, no opening brace gets a line of its own\n"
#ifdef CRUCIO_HAS_BACKEND
    "  language-server  help an editor to understand Crucio, with the Language Server Protocol\n"
    "  debug-adapter    help an editor to run programs step by step, with the Debug Adapter Protocol\n"
#endif
    "  tree <files>     print the syntax tree, for debugging the compiler\n"
    "  help             show this text\n"
    "\n"
#ifdef CRUCIO_HAS_BACKEND
    "options for build, run and test:\n"
    "  --mode <mode>    debug (the default), release-safe or release-fast\n"
    "  --debug-info     let debuggers show the code of release modes too\n"
    "  --find-races     watch the memory of the program, and report when threads use it at the\n"
    "                   same time. Only on Linux, with 'libtsan', which comes with GCC\n"
    "  -l<name>         link with a C library\n"
    "  --framework <name>  link with a framework of macOS; other systems skip it\n"
    "  -I<folder>       look for C headers here too\n"
    "  -D<name>=<value> define a macro for C\n"
    "  --target <name>  system to build for: x86_64 or aarch64, and linux, macos,\n"
    "                   windows, android or none, as in aarch64-linux\n"
    "  --project <dir>  use the project in this folder\n"
    "  --self-contained  use nothing from the system, not even its C library\n"
    "  --loads-libraries  the program loads libraries of the system while it runs, as SDL\n"
    "                   does, so for Linux it uses the C library of the system there\n"
    "  --sysroot <dir>  where the C library of that system is\n"
    "  --linker-script <path>  says where everything goes in memory\n"
    "\n"
    "options for run:\n"
    "  --runner <name>  an emulator that runs programs for another system\n"
    "\n"
    "options for build:\n"
    "  -o <path>        where to write the output\n"
    "  --no-console     do not open a console for the program on Windows\n"
    "  --kind <kind>    executable (the default), static-library, shared-library or object\n"
    "  --header <path>  where to write the C header of a library, instead of next to it\n"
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
    if (command == "format") {
        return formatFiles({arguments.begin() + 1, arguments.end()});
    }
#ifdef CRUCIO_HAS_BACKEND
    if (command == "doc") {
        return writeDocumentation({arguments.begin() + 1, arguments.end()});
    }
    if (command == "language-server") { // Editors may add options such as `--stdio`.
        return serveEditor();
    }
    if (command == "debug-adapter") {
        return serveDebugger();
    }
    if (command == "create") {
        return createProject({arguments.begin() + 1, arguments.end()});
    }
    if (command == "check" && arguments.size() == 1) {
        return checkProject() ? 0 : 1;
    }
    if (command == "test") {
        return test({arguments.begin() + 1, arguments.end()});
    }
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
            failed |= !checkProgram(path);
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
