#pragma once

#include <optional>
#include <string>
#include <vector>

#include "editor_analysis.hpp"
#include "replxx.hxx"

namespace example {

// The errors found in the line being edited, carried through edits until the
// next analysis replaces them, so the underline neither flickers away on each
// key nor lands on the wrong text. Offsets are bytes in the whole input line.
// Only the input thread uses this.
void note_editor_diagnostics(const std::string& text, std::vector<EditorDiagnostic> diagnostics);
// Where the user is typing, as a byte offset into the line. Errors in the
// middle of what is being typed (a name at the cursor, a call whose argument
// list the cursor is in) are not shown yet.
void set_editor_cursor(std::size_t byte_offset);
// The first recorded error that applies to `text` and is not being typed.
std::optional<EditorDiagnostic> editor_diagnostic_for(const std::string& text);
// Underlines that error in red.
void apply_editor_diagnostic_style(const std::string& text, replxx::Replxx::colors_t& colors);
// The error message as shown after the line: one line, shortened.
std::string editor_diagnostic_text(const EditorDiagnostic& diagnostic);

} // namespace example
