// The analysis protocol (see analysis_protocol.h).
#include "driver/analysis_protocol.h"

#include "base/text.h"
#include "base/failure.h"
#include "driver/source_tools.h"

namespace azora {

std::string AnalysisProtocol::json(const std::string& value) {
    std::string out = "\"";
    for (unsigned char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 32) {
                    static const char* digits = "0123456789abcdef";
                    out += "\\u00";
                    out += digits[c >> 4];
                    out += digits[c & 15];
                } else {
                    out += (char)c;
                }
        }
    }
    return out + "\"";
}

const StringLineIndex* AnalysisProtocol::index(const std::string& source) {
    auto found = indexes.find(source);
    if (found != indexes.end()) return &found->second;
    const SourceUnit* unit = snapshot.sources.get(source);
    if (!unit) return nullptr;
    return &indexes.emplace(source, StringLineIndex(unit->text)).first->second;
}

std::string AnalysisProtocol::located(const SourceSpan& span) {
    const StringLineIndex* lines = index(span.source);
    SourcePosition start = lines ? lines->position(span.start, PositionEncoding::UTF8) : SourcePosition{};
    SourcePosition end = lines ? lines->position(span.endExclusive, PositionEncoding::UTF8) : SourcePosition{};
    return "\"start\":" + str(span.start) + ",\"end\":" + str(span.endExclusive) + ",\"startLine\":" + str(start.line) +
           ",\"startByte\":" + str(start.character) + ",\"endLine\":" + str(end.line) + ",\"endByte\":" + str(end.character);
}

std::string AnalysisProtocol::range(const SourceSpan& span) { return "{\"source\":" + json(span.source) + "," + located(span) + "}"; }

std::string AnalysisProtocol::diagnostics() {
    std::string out;
    for (size_t i = 0; i < snapshot.diagnostics.size(); i++) {
        const AzoraDiagnostic& diagnostic = snapshot.diagnostics[i];
        const SourceSpan& span = diagnostic.primary.span;
        if (i > 0) out += ",";
        out += "{\"code\":" + json(diagnostic.code) + ",\"severity\":" + json(severityName(diagnostic.severity)) +
               ",\"message\":" + json(DiagnosticRenderer::summary(diagnostic)) + ",\"source\":" + json(span.source) + "," + located(span);
        if (!diagnostic.related.empty()) {
            out += ",\"related\":[";
            for (size_t j = 0; j < diagnostic.related.size(); j++) {
                if (j) out += ",";
                const RelatedLocation& related = diagnostic.related[j];
                out += "{\"message\":" + json(related.message) + ",\"source\":" + json(related.span.source) + "," + located(related.span) + "}";
            }
            out += "]";
        }
        out += "}";
    }
    return out;
}

std::string AnalysisProtocol::hover(const std::string& source, int32_t offset) {
    std::optional<SemanticHover> hover = snapshot.semanticFacts.hover(source, offset);
    if (!hover) return "null";
    std::string documentation;
    auto target = snapshot.semanticFacts.definition(source, offset);
    if (target) {
        if (const auto* unit = snapshot.sources.get(target->source)) {
            int32_t line = index(target->source)->position(target->start, PositionEncoding::UTF8).line + 1;
            try {
                auto body = azora::source::hoverDocumentation(unit->text, line);
                if (!body.empty()) documentation = ",\"documentation\":" + json(body);
            } catch (const CompileFailure&) {
                // Incomplete edits must not suppress a valid semantic hover.
            }
        }
    }
    return "{\"range\":" + range(hover->span) + ",\"name\":" + (hover->name ? json(*hover->name) : "null") + ",\"type\":" + json(hover->type) + documentation + "}";
}

std::string AnalysisProtocol::definition(const std::string& source, int32_t offset) {
    std::optional<SourceSpan> definition = snapshot.semanticFacts.definition(source, offset);
    return definition ? range(*definition) : "null";
}

std::string AnalysisProtocol::complete(const std::string& source, int32_t offset, const std::string& prefix) {
    std::vector<SemanticSymbol> items = snapshot.semanticFacts.complete(source, offset, prefix);
    std::string out = "[";
    for (size_t i = 0; i < items.size(); i++) {
        if (i > 0) out += ",";
        out += "{\"name\":" + json(items[i].name) + ",\"kind\":" + json(items[i].kind) + ",\"type\":" + json(items[i].type) +
               ",\"definition\":" + (items[i].declaration ? range(*items[i].declaration) : "null") + "}";
    }
    return out + "]";
}

std::string AnalysisProtocol::line(int64_t version, const std::string& queryFields) {
    return "{\"protocol\":1,\"version\":" + str((long long)version) + ",\"snapshot\":" + json(snapshot.id) + ",\"completeness\":" +
           json(completenessName(snapshot.completeness)) + ",\"diagnostics\":[" + diagnostics() + "]" + queryFields + "}";
}

}  // namespace azora
