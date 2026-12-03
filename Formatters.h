// Formatters.h - language-aware code formatters for the editor.
// Self-contained, no Win32/Oracle dependencies, all hand-written (no external
// or licensed formatting library). See Formatters.cpp for per-language notes.
#pragma once
#include <string>

namespace fmt {

enum class Lang { Sql, PlSql, C, Cpp, Java, Perl, Python, Json, Xml };

// Display name for menus / status bar.
const char *langName(Lang l);

// Format 'src' according to 'lang'. Always returns a string (worst case the
// input with whitespace tidied); never throws.
std::string formatCode(const std::string &src, Lang lang);

} // namespace fmt
