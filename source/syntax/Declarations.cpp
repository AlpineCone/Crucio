#include "syntax/Declarations.h"

#include "syntax/Walk.h"

namespace crucio {

Name nameOf(const Node* node) {
    switch (node->kind) {
    case NodeKind::FunctionDecl: return as<FunctionDecl>(node)->name;
    case NodeKind::StructDecl: return as<StructDecl>(node)->name;
    case NodeKind::EnumDecl: return as<EnumDecl>(node)->name;
    case NodeKind::InterfaceDecl: return as<InterfaceDecl>(node)->name;
    case NodeKind::AliasDecl: return as<AliasDecl>(node)->name;
    case NodeKind::GlobalDecl: return as<GlobalDecl>(node)->name;
    case NodeKind::FieldDecl: return as<FieldDecl>(node)->name;
    case NodeKind::VariantDecl: return as<VariantDecl>(node)->name;
    default: return {};
    }
}

const Modifiers* modifiersOf(const Node* node) {
    switch (node->kind) {
    case NodeKind::FunctionDecl: return &as<FunctionDecl>(node)->modifiers;
    case NodeKind::StructDecl: return &as<StructDecl>(node)->modifiers;
    case NodeKind::EnumDecl: return &as<EnumDecl>(node)->modifiers;
    case NodeKind::InterfaceDecl: return &as<InterfaceDecl>(node)->modifiers;
    case NodeKind::AliasDecl: return &as<AliasDecl>(node)->modifiers;
    case NodeKind::GlobalDecl: return &as<GlobalDecl>(node)->modifiers;
    case NodeKind::FieldDecl: return &as<FieldDecl>(node)->modifiers;
    default: return nullptr;
    }
}

List<Node*> membersOf(const Node* node) {
    switch (node->kind) {
    case NodeKind::StructDecl: return as<StructDecl>(node)->members;
    case NodeKind::EnumDecl: return as<EnumDecl>(node)->members;
    case NodeKind::InterfaceDecl: return as<InterfaceDecl>(node)->members;
    default: return {};
    }
}

uint32_t endOfHead(const SyntaxTree& tree, const Node* node) {
    const auto& tokens = tree.source.tokens;
    uint32_t end = node->endToken;
    if (const auto* function = as<FunctionDecl>(node); function != nullptr && function->body != nullptr) {
        return function->body->firstToken;
    }
    if (node->kind == NodeKind::StructDecl || node->kind == NodeKind::EnumDecl || node->kind == NodeKind::InterfaceDecl) {
        for (uint32_t i = node->firstToken; i < end; ++i) {
            if (tokens[i].kind == TokenKind::LeftBrace) {
                return i;
            }
        }
        return end;
    }
    if (end > node->firstToken && tokens[end - 1].kind == TokenKind::Semicolon) {
        --end;
    }
    return end;
}

const Node* findDeclaration(const SyntaxTree& tree, uint32_t offset) {
    const auto& tokens = tree.source.tokens;
    const Node* found = nullptr;
    const std::function<void(const Node*)> visit = [&](const Node* node) {
        if (found != nullptr || node->endToken <= node->firstToken || tokens[node->firstToken].range.begin > offset ||
            tokens[node->endToken - 1].range.end <= offset) {
            return;
        }
        if (const Name name = nameOf(node); name && tokens[name.token].range.begin == offset) {
            found = node;
            return;
        }
        forEachChild(node, visit);
    };
    for (const Node* item : tree.items) {
        visit(item);
    }
    return found;
}

} // namespace crucio
