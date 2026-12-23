#pragma once

#include "server/Workspace.h"

#include <llvm/Support/JSON.h>

#include <string>

namespace crucio {

/// Answers what an editor asks about a file, in the form of the Language Server
/// Protocol. Every function may give null, which means that there is nothing to say.
class Answers {
public:
    explicit Answers(Workspace& workspace) : workspace(workspace) {}

    llvm::json::Value hover(const std::string& path, EditorPosition position);
    llvm::json::Value definition(const std::string& path, EditorPosition position);
    llvm::json::Value typeDefinition(const std::string& path, EditorPosition position);
    llvm::json::Value implementations(const std::string& path, EditorPosition position);
    llvm::json::Value references(const std::string& path, EditorPosition position, bool withDeclaration);
    llvm::json::Value highlights(const std::string& path, EditorPosition position);
    llvm::json::Value prepareRename(const std::string& path, EditorPosition position);
    /// Sets `problem` if the name cannot be changed.
    llvm::json::Value rename(const std::string& path, EditorPosition position, const std::string& name, std::string& problem);
    llvm::json::Value symbols(const std::string& path);
    llvm::json::Value symbolsOfAll(const std::string& query);
    llvm::json::Value foldings(const std::string& path);
    llvm::json::Value selections(const std::string& path, const std::vector<EditorPosition>& positions);
    llvm::json::Value colors(const std::string& path);
    llvm::json::Value typeHints(const std::string& path, EditorPosition from, EditorPosition to);
    llvm::json::Value formatting(const std::string& path);
    llvm::json::Value signature(const std::string& path, EditorPosition position);
    llvm::json::Value fixes(const std::string& path, EditorPosition from, EditorPosition to);

    /// What may be written at a place. Keeps the answer for `details`.
    llvm::json::Value suggestions(const std::string& path, EditorPosition position);
    /// Adds the documentation to one of the last suggestions.
    llvm::json::Value details(llvm::json::Object item);

    /// The problems in all files that `path` is a part of, by the path of each file.
    /// Those without any are there as well.
    std::map<std::string, llvm::json::Array> problems(const std::string& path);

    /// The kinds of words that `colors` tells apart, in the order of their numbers.
    static llvm::json::Array colorNames();

private:
    /// A name in a file, and what it means.
    struct Place {
        std::shared_ptr<const View> view;
        const Module* module = nullptr;
        const NameUse* use = nullptr;
        const Definition* definition = nullptr;
    };
    struct SuggestedView {
        std::shared_ptr<const View> view;
        std::vector<Definition> items;
    };

    Workspace& workspace;
    SuggestedView suggested;

    Place find(const std::string& path, EditorPosition position);
    llvm::json::Value rangeOf(const Module& module, SourceRange range) const;
    llvm::json::Value locationOf(const Module& module, SourceRange range);
    /// Where something is declared, or null.
    llvm::json::Value locationOf(const View& view, const Definition& definition);
    /// The same name in an interface and in what implements it.
    static std::vector<const Definition*> family(const View& view, const Definition* definition);
    std::vector<std::pair<const Module*, SourceRange>> usesOf(const View& view, const std::vector<const Definition*>& definitions) const;

    static std::string codeOf(const View& view, const Definition& definition);
    static std::string documentationOf(const View& view, const Definition& definition);
    static std::string describe(const View& view, const Definition& definition);
    static std::optional<Headers::Description> describeInC(const View& view, const Definition& definition);
};

/// The address of a file for the editor, and back.
std::string addressOf(const std::string& path);
std::string pathOfAddress(const std::string& address);

/// Where another import goes, and what to write there.
uint32_t placeForImport(const Module& module);
std::string textForImport(const Module& module, const std::string& name);

llvm::json::Object positionToJson(EditorPosition position);

} // namespace crucio
