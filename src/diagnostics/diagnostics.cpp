// Compiler diagnostics (see diagnostics.h).
#include "diagnostics/diagnostics.h"

#include "base/failure.h"
#include "base/text.h"

#include <unordered_set>

namespace azora {

const char* severityName(DiagnosticSeverity severity) {
    switch (severity) {
        case DiagnosticSeverity::ERROR: return "error";
        case DiagnosticSeverity::WARNING: return "warning";
        case DiagnosticSeverity::INFORMATION: return "information";
        case DiagnosticSeverity::HINT: return "hint";
    }
    unreachable("severityName");
}

namespace Diagnostics {

namespace {

AzoraDiagnostic diagnostic(const char* code, DiagnosticStage stage, DiagnosticSeverity severity, LabeledSpan primary) {
    AzoraDiagnostic out;
    out.code = code;
    out.stage = stage;
    out.severity = severity;
    out.primary = std::move(primary);
    return out;
}

}  // namespace

AzoraDiagnostic unexpectedCharacter(std::string character, LabeledSpan primary) {
    AzoraDiagnostic out = diagnostic("AZ-LEX-0001", DiagnosticStage::LEXER, DiagnosticSeverity::ERROR, std::move(primary));
    out.detail = UnexpectedCharacter{std::move(character)};
    return out;
}

AzoraDiagnostic unexpectedToken(UnexpectedToken detail, LabeledSpan primary, std::vector<DiagnosticFix> fixes) {
    AzoraDiagnostic out = diagnostic("AZ-PAR-0003", DiagnosticStage::PARSER, DiagnosticSeverity::ERROR, std::move(primary));
    out.fixes = std::move(fixes);
    out.detail = std::move(detail);
    return out;
}

AzoraDiagnostic missingToken(std::string expected, LabeledSpan primary, std::vector<DiagnosticFix> fixes) {
    AzoraDiagnostic out = diagnostic("AZ-PAR-0004", DiagnosticStage::PARSER, DiagnosticSeverity::ERROR, std::move(primary));
    out.fixes = std::move(fixes);
    out.detail = MissingToken{std::move(expected)};
    return out;
}

AzoraDiagnostic undefinedSymbol(UndefinedSymbol detail, LabeledSpan primary, std::vector<DiagnosticFix> fixes) {
    AzoraDiagnostic out = diagnostic("AZ-SYM-0001", DiagnosticStage::SYMBOLS, DiagnosticSeverity::ERROR, std::move(primary));
    out.fixes = std::move(fixes);
    out.detail = std::move(detail);
    return out;
}

AzoraDiagnostic typeMismatch(std::string expected, std::string actual, LabeledSpan primary) {
    AzoraDiagnostic out = diagnostic("AZ-TYP-0001", DiagnosticStage::TYPES, DiagnosticSeverity::ERROR, std::move(primary));
    out.detail = TypeMismatch{std::move(expected), std::move(actual)};
    return out;
}

AzoraDiagnostic unusedDeclaration(std::string name, std::string declarationKind, LabeledSpan primary, std::vector<DiagnosticFix> fixes) {
    AzoraDiagnostic out = diagnostic("AZ-SEM-0001", DiagnosticStage::SEMANTIC, DiagnosticSeverity::WARNING, std::move(primary));
    out.fixes = std::move(fixes);
    out.tags = {DiagnosticTag::UNNECESSARY};
    out.suppression = "Unused";
    out.detail = UnusedDeclaration{std::move(name), std::move(declarationKind)};
    return out;
}

AzoraDiagnostic redundantVariantQualifier(std::string qualifier, std::string variant, LabeledSpan primary, std::vector<DiagnosticFix> fixes) {
    AzoraDiagnostic out = diagnostic("AZ-SEM-0002", DiagnosticStage::SEMANTIC, DiagnosticSeverity::HINT, std::move(primary));
    out.fixes = std::move(fixes);
    out.tags = {DiagnosticTag::UNNECESSARY};
    out.suppression = "RedundantQualifier";
    out.detail = RedundantVariantQualifier{std::move(qualifier), std::move(variant)};
    return out;
}

AzoraDiagnostic useAfterTake(std::string place, LabeledSpan primary, SourceSpan takenAt, std::vector<DiagnosticSuggestion> suggestions) {
    AzoraDiagnostic out = diagnostic("AZ-OWN-0002", DiagnosticStage::OWNERSHIP, DiagnosticSeverity::ERROR, std::move(primary));
    out.suggestions = std::move(suggestions);
    out.related = {RelatedLocation{takenAt, "ownership was transferred here"}};
    out.detail = UseAfterTake{std::move(place), std::move(takenAt)};
    return out;
}

AzoraDiagnostic internalCompilerFailure(std::string crashId, std::string phase, LabeledSpan primary) {
    AzoraDiagnostic out = diagnostic("AZ-CMP-9999", DiagnosticStage::COMPILER, DiagnosticSeverity::ERROR, std::move(primary));
    out.detail = InternalCompilerFailure{std::move(crashId), std::move(phase)};
    return out;
}

AzoraDiagnostic legacyUnstructured(std::string message, DiagnosticStage stage, DiagnosticSeverity severity, LabeledSpan primary,
                                   std::string code, std::vector<DiagnosticFix> fixes, std::optional<std::string> suppression) {
    AzoraDiagnostic out;
    out.code = std::move(code);
    out.stage = stage;
    out.severity = severity;
    out.primary = std::move(primary);
    out.fixes = std::move(fixes);
    out.suppression = std::move(suppression);
    out.detail = LegacyUnstructuredDiagnostic{std::move(message)};
    return out;
}

}  // namespace Diagnostics

namespace DiagnosticRenderer {

std::string summary(const UndefinedSymbol& diagnostic) {
    const char* kind = "value";
    switch (diagnostic.namespace_) {
        case SymbolNamespace::SPEC_OR_DECORATOR: kind = "spec or decorator"; break;
        case SymbolNamespace::VALUE: kind = "value"; break;
        case SymbolNamespace::TYPE: kind = "type"; break;
        case SymbolNamespace::FUNCTION: kind = "function"; break;
        case SymbolNamespace::MODULE: kind = "module"; break;
        case SymbolNamespace::MEMBER: kind = "member"; break;
    }
    std::string out = std::string("undefined ") + kind + " '" + diagnostic.symbol + "'";
    if (diagnostic.providerModule) {
        const std::string& module = *diagnostic.providerModule;
        out += " - '" + diagnostic.symbol + "' is provided by '" + module + "': add 'import " + module + "::" + diagnostic.symbol + "'";
    }
    // A scope's member is reached through the scope, as a scope type is.
    if (!diagnostic.candidates.empty() && !diagnostic.providerModule) {
        out += "; '" + diagnostic.symbol + "' is part of scope '" + substringBeforeLast(diagnostic.candidates[0].name, "::") + "', use ";
        for (size_t i = 0; i < diagnostic.candidates.size(); i++) {
            if (i > 0) out += " or ";
            out += "'" + diagnostic.candidates[i].name + "'";
        }
        out += " instead";
    }
    return out;
}

std::string summary(const AzoraDiagnostic& diagnostic) {
    struct Render {
        std::string operator()(const UnexpectedCharacter& d) const { return "unexpected character '" + d.character + "'"; }
        std::string operator()(const UnexpectedToken& d) const {
            return std::string("unexpected ") + tokenTypeName(d.found) + "; expected " + join(d.expected, " or ");
        }
        std::string operator()(const MissingToken& d) const { return "expected '" + d.expected + "'"; }
        std::string operator()(const UndefinedSymbol& d) const { return summary(d); }
        std::string operator()(const TypeMismatch& d) const { return "expected " + d.expected + ", found " + d.actual; }
        std::string operator()(const UnusedDeclaration& d) const { return d.declarationKind + " '" + d.name + "' is never used"; }
        std::string operator()(const RedundantVariantQualifier& d) const {
            return "the expected type is already known; write '." + d.variant + "' instead of '" + d.qualifier + "." + d.variant + "'";
        }
        std::string operator()(const UseAfterTake& d) const { return "'" + d.place + "' is unavailable after ownership was transferred"; }
        std::string operator()(const InternalCompilerFailure& d) const {
            return "the compiler failed internally during " + d.phase + " (crash " + d.crashId + ")";
        }
        std::string operator()(const LegacyUnstructuredDiagnostic& d) const { return d.message; }
    };
    return std::visit(Render{}, diagnostic.detail);
}

}  // namespace DiagnosticRenderer

namespace DiagnosticRegistry {

const std::vector<DiagnosticDescriptor>& descriptors() {
    static const std::vector<DiagnosticDescriptor> all = [] {
        std::vector<DiagnosticDescriptor> list = {
            {"AZ-LEX-0001", "Unexpected character", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-PAR-0003", "Unexpected token", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-PAR-0004", "Missing token", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-SYM-0001", "Undefined symbol", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-TYP-0001", "Type mismatch", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-SEM-0001", "Unused declaration", DiagnosticSeverity::WARNING, "Unused", std::nullopt},
            {"AZ-SEM-0002", "Redundant variant qualifier", DiagnosticSeverity::HINT, "RedundantQualifier", std::nullopt},
            {"AZ-OWN-0002", "Use after take", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-CFG-0001", "Invalid compiler or standard library configuration", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-MOD-0001", "Module or import error", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-LEX-0002", "Unterminated literal or interpolation", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-PAR-0001", "Invalid syntax", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-SYM-0002", "Duplicate declaration", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-SYM-0003", "Unavailable member or method", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-SYM-0004", "Unresolved declaration", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-TYP-0002", "Invalid assignment or type mismatch", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-TYP-0003", "Invalid argument", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-TYP-0004", "Invalid integer literal or operation", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-TYP-0005", "Spec cannot be used as a value type", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-TYP-0006", "Invalid pointer dereference", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-BOR-0001", "Invalid borrow", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-OWN-0001", "Ownership violation", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-SEM-0003", "Deprecated declaration", DiagnosticSeverity::WARNING, std::nullopt, std::nullopt},
            {"AZ-SEM-0004", "Experimental declaration", DiagnosticSeverity::WARNING, std::nullopt, std::nullopt},
            {"AZ-SEM-0005", "Change lost on a copy", DiagnosticSeverity::WARNING, std::nullopt, std::nullopt},
            {"AZ-SEM-0006", "Other compiler warning", DiagnosticSeverity::WARNING, std::nullopt, std::nullopt},
            {"AZ-SEM-0007", "Missing or invalid spec implementation", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-SEM-0008", "Invalid mutation or access", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-CMP-9000", "Other compiler error", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
            {"AZ-CMP-9999", "Internal compiler failure", DiagnosticSeverity::ERROR, std::nullopt, std::nullopt},
        };
        std::unordered_set<std::string> codes;
        for (const DiagnosticDescriptor& descriptor : list) {
            if (!codes.insert(descriptor.code).second) failWith(FailureKind::IllegalArgument, "duplicate diagnostic code");
        }
        return list;
    }();
    return all;
}

}  // namespace DiagnosticRegistry

}  // namespace azora
