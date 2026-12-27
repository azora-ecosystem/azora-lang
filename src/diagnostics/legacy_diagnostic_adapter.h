// Structured diagnostics for messages from passes that report text.
//
// The one permitted reverse adapter while passes move away from strings:
// tooling consumes its structured result and never parses text itself.
#pragma once

#include "diagnostics/diagnostics.h"

namespace azora {

namespace LegacyDiagnosticAdapter {
/** Only a message naming a source line should acquire a source excerpt. */
std::optional<int32_t> sourceLine(const std::string& message);
/**
 * [rawMessage] as a diagnostic located in [source]: a use after take, a type
 * mismatch, an unused variable or a missing closing token where the message
 * says so, else an unstructured diagnostic on the line it names. A `warning:`
 * message is a warning whatever [defaultSeverity] says.
 */
AzoraDiagnostic convert(const std::string& rawMessage, const SourceUnit& source,
                        DiagnosticSeverity defaultSeverity = DiagnosticSeverity::ERROR,
                        DiagnosticStage defaultStage = DiagnosticStage::SEMANTIC);
}  // namespace LegacyDiagnosticAdapter

}  // namespace azora
