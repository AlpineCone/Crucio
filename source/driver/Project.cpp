#include "driver/Build.h"
#include "driver/Project.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <iostream>

namespace crucio {

namespace {

/// Gets the parts of a constant. The checker has made sure of all types.
class Reader {
public:
    explicit Reader(const Expr& expr) : expr(resolve(&expr)) {}

    Reader field(std::string_view name) const {
        const List<Field> fields = expr->type->structure->fields;
        const auto index = static_cast<size_t>(std::ranges::find(fields, name, &Field::name) - fields.begin());
        return Reader(*expr->items[index]);
    }
    std::string text() const { return std::string(expr->text); }
    /// The number of the variant of an enum.
    bool boolean() const { return !expr->integer->isZero(); }
    uint64_t variant() const { return expr->index; }

    std::vector<Reader> list() const {
        const Expr* array = nullptr;
        uint64_t first = 0;
        std::optional<uint64_t> length;
        if (expr->kind == ExprKind::ArraySlice) {
            array = resolve(expr->a);
        } else if (expr->kind == ExprKind::MakeSlice) { // A pointer to an element, and a length.
            length = expr->b->integer->getZExtValue();
            const Expr* place = expr->a->a;
            if (place->kind == ExprKind::Element) {
                first = place->b->integer->getZExtValue();
                place = place->a;
            }
            array = resolve(place);
        }
        std::vector<Reader> result;
        if (array == nullptr) {
            return result;
        }
        const uint64_t count = length.value_or(array->type->is(TypeKind::Array) ? array->type->length : 1);
        for (uint64_t i = first; i < first + count; ++i) {
            result.emplace_back(array->kind == ExprKind::Array ? *array->items[i] : *array->a);
        }
        return result;
    }
    std::vector<std::string> texts() const {
        std::vector<std::string> result;
        for (const Reader& one : list()) {
            result.push_back(one.text());
        }
        return result;
    }

private:
    const Expr* expr;

    static const Expr* resolve(const Expr* expr) {
        while (expr->kind == ExprKind::Global || expr->kind == ExprKind::Temporary) {
            expr = expr->kind == ExprKind::Global ? expr->global->value : expr->a;
        }
        return expr;
    }
};

bool isPlainName(std::string_view name) {
    return !name.empty() && std::ranges::all_of(name, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

/// Whether a package can be imported with this name.
bool isImportName(std::string_view name) {
    return isPlainName(name) && !name.contains('-') && !(name[0] >= '0' && name[0] <= '9') && keywordKind(name) == TokenKind::Name;
}

} // namespace

std::optional<std::filesystem::path> findProject(const std::filesystem::path& start) {
    std::error_code failure;
    std::filesystem::path folder = std::filesystem::absolute(start, failure).lexically_normal();
    while (!failure) {
        if (std::filesystem::is_regular_file(folder / "project.cru", failure)) {
            return folder;
        }
        if (!folder.has_relative_path()) {
            break;
        }
        failure.clear();
        folder = folder.parent_path();
    }
    return std::nullopt;
}

bool readProject(const std::filesystem::path& folder, const TargetOptions& target, Project& project) {
    Options options;
    options.source = (folder / "project.cru").generic_string();
    options.target = target;
    Analysis analysis;
    if (!analyze(options, analysis)) {
        return false;
    }
    const auto found = std::ranges::find_if(analysis.program.globals, [&](const Global& global) {
        return global.name == "project" && global.module == &analysis.set.modules[0];
    });
    if (found == analysis.program.globals.end() || !found->type->is(TypeKind::Struct) || found->type->structure->name != "Project") {
        return fail("'project' in '" + options.source + "' is no 'Project'");
    }

    const auto inFolder = [&](const std::string& path) { return (folder / path).lexically_normal().generic_string(); };
    const auto allInFolder = [&](std::vector<std::string> paths) {
        std::ranges::transform(paths, paths.begin(), inFolder);
        return paths;
    };
    const auto wrong = [&](const std::string& message) { return fail(options.source + ": " + message); };

    const Reader reader(*found->value);
    project.folder = folder;
    project.name = reader.field("name").text();
    project.version = reader.field("version").text();
    project.sourceFolder = inFolder(reader.field("sourceFolder").text());
    if (!project.sourceFolder.has_filename()) {
        project.sourceFolder = project.sourceFolder.parent_path(); // It ended with a slash.
    }
    project.targets = reader.field("targets").texts();
    project.files = allInFolder(reader.field("files").texts());
    project.libraries = reader.field("libraries").texts();
    project.frameworks = reader.field("frameworks").texts();
    project.includeFolders = allInFolder(reader.field("includeFolders").texts());
    project.definitions = reader.field("definitions").texts();
    project.loadsLibraries = reader.field("loadsLibraries").boolean();
    if (!isPlainName(project.name)) {
        return wrong("the name of a project has letters, digits, '-' and '_', and not '" + project.name + "'");
    }

    for (const Reader& output : reader.field("outputs").list()) {
        ProjectOutput& made = project.outputs.emplace_back();
        made.name = output.field("name").text();
        made.kind = static_cast<OutputKind>(output.field("kind").variant());
        made.source = output.field("source").text();
        made.files = allInFolder(output.field("files").texts());
        made.libraries = output.field("libraries").texts();
        made.frameworks = output.field("frameworks").texts();
        made.hasConsole = output.field("hasConsole").boolean();
        if (const std::string script = output.field("linkerScript").text(); !script.empty()) {
            made.linkerScript = inFolder(script);
        }
        if (!isPlainName(made.name)) {
            return wrong("the name of an output has letters, digits, '-' and '_', and not '" + made.name + "'");
        }
        if (std::ranges::count(project.outputs, made.name, &ProjectOutput::name) > 1) {
            return wrong("two outputs have the name '" + made.name + "'");
        }
    }
    if (project.outputs.empty()) {
        project.outputs.emplace_back().name = project.name;
    }
    for (ProjectOutput& output : project.outputs) {
        const std::string own = output.kind == OutputKind::Executable ? "main.cru" : output.name + ".cru";
        output.source = output.source.empty() ? (project.sourceFolder / own).generic_string() : inFolder(output.source);
    }

    for (const Reader& dependency : reader.field("dependencies").list()) {
        ProjectDependency& made = project.dependencies.emplace_back();
        made.name = dependency.field("name").text();
        made.git = dependency.field("git").text();
        made.version = dependency.field("version").text();
        made.path = dependency.field("path").text();
        if (!isImportName(made.name) || made.name == "std") {
            return wrong("a package cannot be imported with the name '" + made.name + "'");
        }
        if (std::ranges::count(project.dependencies, made.name, &ProjectDependency::name) > 1) {
            return wrong("two dependencies have the name '" + made.name + "'");
        }
        if (made.git.empty() == made.path.empty()) {
            return wrong("the dependency '" + made.name + "' needs either 'git' or 'path'");
        }
        if (!made.git.empty() && made.version.empty()) {
            return wrong("the dependency '" + made.name + "' needs a 'version'");
        }
        if (!made.path.empty()) {
            made.path = inFolder(made.path);
        }
    }
    return true;
}

int createProject(const std::vector<std::string>& given) {
    std::vector<std::string> arguments = given;
    std::string kind;
    if (const auto option = std::ranges::find(arguments, "--kind"); option != arguments.end() && option + 1 != arguments.end()) {
        const std::string value = *(option + 1);
        if (value != "executable" && value != "static-library" && value != "shared-library") {
            fail("the kind of a project is executable, static-library or shared-library, not '" + value + "'");
            return 2;
        }
        kind = value == "static-library" ? "StaticLibrary" : value == "shared-library" ? "SharedLibrary" : "";
        arguments.erase(option, option + 2);
    }
    if (arguments.size() != 1 || arguments[0].starts_with("-")) {
        fail("give the name of a new folder");
        return 2;
    }
    const std::filesystem::path folder(arguments[0]);
    const std::string name = folder.filename().string();
    if (!isPlainName(name)) {
        fail("the name of a project has letters, digits, '-' and '_', and not '" + name + "'");
        return 2;
    }
    if (!kind.empty() && !isImportName(name)) {
        fail("other projects import a library by its name, so it needs one like a variable, and not '" + name + "'");
        return 2;
    }
    std::error_code failure;
    if (std::filesystem::exists(folder, failure)) {
        fail("'" + folder.string() + "' exists already");
        return 1;
    }
    std::filesystem::create_directories(folder / "source", failure);
    const std::string outputs = kind.empty() ? "" : "    outputs = [Output { name = \"" + name + "\", kind = ." + kind + " }],\n";
    const std::string program = "import std.console;\n\nvoid main()\n{\n    console.printLine(\"Hello, world\");\n}\n";
    const std::string library = "/// Adds two numbers. Programs in C can call it as well, because of 'extern'.\n"
                                "pub extern \"C\" int32 addNumbers(int32 first, int32 second)\n{\n    return first + second;\n}\n\n"
                                "test \"adding numbers\"\n{\n    expect(addNumbers(2, 3) == 5);\n}\n";
    const std::pair<std::filesystem::path, std::string> files[] = {
        {folder / "project.cru", "Project project = Project\n{\n    name = \"" + name + "\",\n" + outputs + "};\n"},
        {folder / "source" / (kind.empty() ? "main.cru" : name + ".cru"), kind.empty() ? program : library},
        {folder / ".gitignore", "/build/\n"},
    };
    for (const auto& [path, text] : files) {
        std::ofstream stream(path, std::ios::binary);
        stream << text;
        if (!stream.good()) {
            fail("cannot write '" + path.string() + "'");
            return 1;
        }
    }
    std::cout << "made '" << folder.generic_string() << "'; go there and use '" << (kind.empty() ? "crucio run" : "crucio build") << "'\n";
    return 0;
}

} // namespace crucio
