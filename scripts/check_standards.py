#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
check_standards.py -- Check C++ source files for coding-standard violations.

Checks implemented:
  1.  #define outside LoggingMacros.hpp
  2.  SCREAMING_SNAKE_CASE identifiers in non-macro contexts
  3.  camelCase identifiers (variables/functions must be snake_case)
  4.  NULL instead of nullptr
  5.  std::size_t instead of size_t
  6.  using namespace std
  7.  noexcept keyword
  8.  final keyword on classes or methods
  9.  #include with double quotes. Banned in library code (no exceptions). In application code,
      double quotes are allowed only for the cpp's own same-directory headers (bare filename, no '/');
      every other include still uses angle brackets. tests/integration_tests/performance exempted.
  10. Lines exceeding 160 characters
  11. Non-ASCII characters
  12. End-of-brace comments (} // ...), except '} // namespaces' and '} // un-named namespace'
  13. Double underscore in user-defined identifiers
  14. Trailing return type syntax (auto f() ->)
  15. Tabs used for indentation
  16. East const style (T const* / T const&)
  17. static function at file scope in .cpp (prefer unnamed namespace)
  18. s_ prefix on class static members
  19. @throws in Doxygen comments (pubsub_itc_fw only)
  20. Missing #pragma once in .hpp files
  21. Template keyword on its own line before <
  22. Banner / divider comment lines (rows of - or =)
  23. #include ordering: external / third-party headers before project headers
  24. A header's namespace must mirror its directory under include/ (Java-style locatability)
  24. Single-argument constructor not declared explicit
  25. Bare true / false literal passed as a function argument
  26. printf family (printf/sprintf/snprintf/fprintf and v- variants); use fmt
  27. Doxygen comment block not preceded by a blank line
  28. A lock in venue code that is not in the table of permitted locks (principle F2)
  29. A raw std::thread in venue code; threads are created through ThreadWithJoinTimeout (principle F8)
  30. A read of the WAL in the sequencer that is not in the table of permitted WAL reads (principle F4)
  31. A decimal integer literal of five or more digits without digit separators (123'456'789), or with them misplaced
  32. A logging macro (PUBSUB_LOG, PUBSUB_LOG_STR, or one of Quill's LOG_ macros) called in the body of a destructor
  33. A configuration setting that may be left out of its file: a call to has_key, a get_required whose result is thrown
      away, or one whose result decides whether the setting is read or a missing setting is replaced, except where the
      table of permitted optional settings lists it with its reason (BUG-0370)
  36. GoogleTest's TempDir(), which is /tmp, a directory the whole machine shares (BUG-0345)

For Java:
  35. A property read with a default, getProperty(name, default), in a component's own code: a setting left out of the
      file would go unnoticed (BUG-0384)

And, for every file of the project rather than C++ alone, when the whole tree is checked:
  34. A file or directory name containing a space or any other white space character, among the files git tracks and the
      new files it would add
"""

from __future__ import annotations
import argparse
import bisect
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

# ── Directories skipped during recursive discovery ────────────────────────────

_EXCLUDE_DIRS = frozenset({
    'build', 'installed', 'cmake-build-debug', 'cmake-build-release',
    '.git', 'thirdparty', '__pycache__',
})

# ── Violation ─────────────────────────────────────────────────────────────────

@dataclass
class Violation:
    """One breach of the rules: the file, the line, and what is wrong."""

    path: Path
    line_number: int
    message: str

    def __str__(self) -> str:
        return f"{self.path}:{self.line_number}: {self.message}"


# ── Comment and string stripping ──────────────────────────────────────────────

_RAW_STRING_PREFIX_RE = re.compile(r'(?:^|[^\w])(?:u8|u|U|L)?R$')


def _token_start(text: str, index: int) -> int:
    """Where the token that ends just before @p index begins: the letters, digits, underscores, dots and quote marks
    before it, which is what a number with digit separators, or a literal's prefix, is made of."""
    start = index
    while start > 0 and (text[start - 1].isalnum() or text[start - 1] in "_.'"):
        start -= 1
    return start


def strip_comments_and_strings(text: str) -> str:
    """
    Replace the interior of C++ comments and string/char literals with spaces,
    preserving newlines so that line numbers remain correct. A raw string literal, R"delimiter( ... )delimiter",
    which may span lines, is blanked to its end. A quote mark inside a number, a digit separator as in 123'456,
    is kept as it is and does not start a character literal.
    """
    result = []
    i = 0
    n = len(text)
    while i < n:
        if text[i] == '"' and _RAW_STRING_PREFIX_RE.search(text[max(0, i - 4):i]):
            # A raw string: R"delimiter( ... )delimiter". Nothing inside is escaped, and it may span lines.
            open_paren = text.find('(', i + 1)
            delimiter = text[i + 1:open_paren] if open_paren != -1 else ''
            closing = ')' + delimiter + '"'
            end = text.find(closing, open_paren + 1) if open_paren != -1 else -1
            end = n if end == -1 else end + len(closing)
            result.append('"')
            result.extend('\n' if c == '\n' else ' ' for c in text[i + 1:end - 1])
            result.append('"' if end <= n and text[end - 1:end] == '"' else ' ')
            i = end
            continue
        if text[i] == "'" and i > 0 and text[_token_start(text, i)].isdigit():
            # A digit separator, inside a number such as 123'456: kept, not a character literal.
            result.append("'")
            i += 1
            continue
        if text[i:i+2] == '/*':
            result.append('/*')
            i += 2
            while i < n and text[i:i+2] != '*/':
                result.append(' ' if text[i] != '\n' else '\n')
                i += 1
            if i < n:
                result.append('*/')
                i += 2
        elif text[i:i+2] == '//':
            result.append('//')
            i += 2
            while i < n and text[i] != '\n':
                result.append(' ')
                i += 1
        elif text[i] == '"':
            result.append('"')
            i += 1
            while i < n and text[i] not in ('"', '\n'):
                if text[i] == '\\' and i + 1 < n:
                    result.append('  ')
                    i += 2
                else:
                    result.append(' ')
                    i += 1
            if i < n and text[i] == '"':
                result.append('"')
                i += 1
        elif text[i] == "'":
            result.append("'")
            i += 1
            while i < n and text[i] not in ("'", '\n'):
                if text[i] == '\\' and i + 1 < n:
                    result.append('  ')
                    i += 2
                else:
                    result.append(' ')
                    i += 1
            if i < n and text[i] == "'":
                result.append("'")
                i += 1
        else:
            result.append(text[i])
            i += 1
    return ''.join(result)


# ── Helpers ───────────────────────────────────────────────────────────────────

_DEFINE_RE = re.compile(r'^\s*#\s*define\b')


def _is_define_line(line: str) -> bool:
    return bool(_DEFINE_RE.match(line))


# ── Check 1: #define outside LoggingMacros.hpp ───────────────────────────────
# Defines inside #ifdef CLANG_TIDY blocks are exempt: they are system-level
# feature-test macros or test-infrastructure workarounds that cannot be
# replaced with constexpr.

_IFDEF_ANY_RE = re.compile(r'^\s*#\s*if(?:def|ndef)?\b')
_IFDEF_CLANG_TIDY_RE = re.compile(r'^\s*#\s*ifdef\s+CLANG_TIDY\b')
_ENDIF_RE = re.compile(r'^\s*#\s*endif\b')

def check_defines(path: Path, lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each #define outside LoggingMacros.hpp, where constexpr or inline does the job without the preprocessor."""
    if path.name == 'LoggingMacros.hpp':
        return []
    violations = []
    ifdef_stack: list[bool] = []  # True = this nesting level is a CLANG_TIDY block
    for i, (line, sline) in enumerate(zip(lines, stripped), 1):
        raw = line.strip()
        if _IFDEF_CLANG_TIDY_RE.match(raw):
            ifdef_stack.append(True)
        elif _IFDEF_ANY_RE.match(raw):
            ifdef_stack.append(False)
        elif _ENDIF_RE.match(raw) and ifdef_stack:
            ifdef_stack.pop()
        if any(ifdef_stack):
            continue
        if _DEFINE_RE.match(sline):
            violations.append(Violation(path, i,
                '#define used outside LoggingMacros.hpp; use constexpr or inline instead'))
    return violations


# ── Check 2: SCREAMING_SNAKE_CASE in non-macro contexts ──────────────────────
# Extracts only the *declared* identifier from a constexpr declaration so that
# SCREAMING names used on the right-hand side (e.g. system constants such as
# INET6_ADDRSTRLEN) are not falsely flagged.

_SCREAMING_DECL_EXTRACT_RE = re.compile(
    r'\b(?:static\s+)?constexpr\s+'   # constexpr keyword
    r'[\w:<>*&\s]+?\s+'               # type (non-greedy)
    r'([A-Z][A-Z0-9]*(?:_[A-Z0-9]+)+)'  # SCREAMING declared name
    r'\s*[=;{\[]'                     # followed by =, ;, {, or [
)

def check_screaming_snake_case(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each constant named in SCREAMING_SNAKE_CASE, a style kept for macros."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _is_define_line(line):
            continue
        match = _SCREAMING_DECL_EXTRACT_RE.search(line)
        if match:
            name = match.group(1)
            violations.append(Violation(path, i,
                f"SCREAMING_SNAKE_CASE constant '{name}' -- "
                f"only macros may use SCREAMING_SNAKE_CASE; use snake_case for constants"))
    return violations


# ── Check 3: camelCase identifiers ───────────────────────────────────────────
# Variables, parameters, and function names must be snake_case.
# PascalCase (class/struct/type names) is correct and is not flagged here.

_CAMEL_CASE_RE = re.compile(r'\b([a-z][a-z0-9]*[A-Z][a-zA-Z0-9]*)\b')

# Known external/standard identifiers that legitimately use camelCase.
_CAMEL_CASE_ALLOWED = frozenset({
    'nullptr', 'noexcept', 'constexpr', 'sizeof', 'alignof', 'decltype',
    'reinterpret_cast', 'static_cast', 'dynamic_cast', 'const_cast',
    'typeid', 'true', 'false',
    # The Avro C++ library, which tests use to check the venue's own Avro encoder.
    'compileJsonSchemaFromFile', 'memoryInputStream', 'memoryOutputStream',
    'binaryDecoder', 'binaryEncoder', 'validatingDecoder', 'validatingEncoder', 'fieldCount',
})

def check_camel_case(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each variable or function named in camelCase rather than snake_case."""
    violations = []
    seen_on_line: set[int] = set()
    for i, line in enumerate(stripped, 1):
        if _is_define_line(line):
            continue
        if line.lstrip().startswith('#include'):
            continue
        for match in _CAMEL_CASE_RE.finditer(line):
            name = match.group(1)
            if name in _CAMEL_CASE_ALLOWED:
                continue
            if i not in seen_on_line:
                violations.append(Violation(path, i,
                    f"camelCase identifier '{name}' -- use snake_case for variables and functions"))
                seen_on_line.add(i)
    return violations


# ── Check 4: NULL instead of nullptr ─────────────────────────────────────────

_NULL_RE = re.compile(r'\bNULL\b')

def check_null(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each use of NULL, where nullptr is meant."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _NULL_RE.search(line):
            violations.append(Violation(path, i, "NULL used; use nullptr instead"))
    return violations


# ── Check 5: std::size_t instead of size_t ───────────────────────────────────

_STD_SIZE_T_RE = re.compile(r'\bstd::size_t\b')

def check_std_size_t(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each std::size_t, which is written size_t here."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _STD_SIZE_T_RE.search(line):
            violations.append(Violation(path, i,
                "std::size_t used; write size_t instead (the typedef needs no qualification)"))
    return violations


# ── Check 6: using namespace std ─────────────────────────────────────────────

_USING_NS_STD_RE = re.compile(r'\busing\s+namespace\s+std\b')

def check_using_namespace_std(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each using namespace std."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _USING_NS_STD_RE.search(line):
            violations.append(Violation(path, i, "'using namespace std' is banned"))
    return violations


# ── Check 7: noexcept ─────────────────────────────────────────────────────────

_NOEXCEPT_RE = re.compile(r'\bnoexcept\b')

def check_noexcept(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each noexcept, which the coding rules ban everywhere, destructors included."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _NOEXCEPT_RE.search(line):
            violations.append(Violation(path, i,
                "'noexcept' is banned (coding rules: do not use noexcept, not even on dtors)"))
    return violations


# ── Check 8: final keyword ────────────────────────────────────────────────────

_FINAL_CLASS_RE = re.compile(r'\b(?:class|struct)\s+\w+\s+final\b')
_FINAL_METHOD_RE = re.compile(r'\)\s*(?:const\s+)?final\b')

def check_final(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each use of the final keyword, which the coding rules ban."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _FINAL_CLASS_RE.search(line) or _FINAL_METHOD_RE.search(line):
            violations.append(Violation(path, i,
                "'final' keyword is banned (coding rules: do not use final)"))
    return violations


# ── Check 9: #include with double quotes ─────────────────────────────────────
# The rule: includes use angle brackets, with one exception. Library code has no
# exceptions -- every include uses angle brackets. Application code (under
# 'applications/') uses double quotes only for the headers that sit alongside the
# cpp (its own local headers, bare filename, no '/'); every other include, including
# any header referenced by a path, still uses angle brackets. A double-quoted include
# that contains a '/' is a cross-library reference and is always a violation.
# Exempted entirely: test, integration-test, and performance directories.

_INCLUDE_QUOTE_RE = re.compile(r'^\s*#\s*include\s+"([^"]*)"')
_INCLUDE_QUOTE_EXEMPT_DIRS = frozenset({'tests', 'integration_tests', 'performance'})

def check_include_quotes(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each #include written with double quotes rather than angle brackets, except in test and performance code."""
    if any(part in _INCLUDE_QUOTE_EXEMPT_DIRS for part in path.parts):
        return []
    is_application = 'applications' in path.parts
    violations = []
    for i, line in enumerate(lines, 1):
        m = _INCLUDE_QUOTE_RE.match(line)
        if m:
            included = m.group(1)
            if is_application and '/' not in included:
                continue  # local app header -- double quotes are fine
            violations.append(Violation(path, i,
                '#include uses double quotes; all includes must use <angle brackets>'))
    return violations


# ── Check 10: lines exceeding 160 characters ─────────────────────────────────

def check_line_length(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each line longer than 160 characters."""
    violations = []
    for i, line in enumerate(lines, 1):
        length = len(line.rstrip('\n\r'))
        if length > 160:
            violations.append(Violation(path, i,
                f"line length {length} exceeds 160-character limit"))
    return violations


# ── Check 11: non-ASCII characters ───────────────────────────────────────────

def check_non_ascii(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each character outside ASCII, by its code point and column."""
    violations = []
    for i, line in enumerate(lines, 1):
        for col, ch in enumerate(line, 1):
            if ord(ch) > 127:
                violations.append(Violation(path, i,
                    f"non-ASCII character U+{ord(ch):04X} at column {col} "
                    f"(source files must contain only ASCII)"))
                break
    return violations


# ── Check 12: end-of-brace comments ─────────────────────────────────────────
# Two permitted forms only:
#   '} // namespaces'         — closes one or more named namespaces (no name
#                               repeated, so nothing rots when namespaces are renamed)
#   '} // un-named namespace' — closes an unnamed namespace

_BRACE_COMMENT_RE = re.compile(r'\}\s*//')
_BRACE_COMMENT_ALLOWED_RE = re.compile(
    r'\}\s*//\s*(?:namespaces|un-named namespace)\s*$'
)
_BRACE_COMMENT_NAMED_NS_RE = re.compile(r'\}\s*//\s*namespace\b')
_BRACE_COMMENT_UNNAMED_NS_RE = re.compile(r'\}\s*//\s*(?:unnamed|anonymous)\s*namespace\b')

def check_brace_comments(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each comment after a closing brace, except the two forms the rules ask for at the end of a namespace:
    '} // namespaces' and '} // un-named namespace'."""
    violations = []
    for i, line in enumerate(lines, 1):
        if _BRACE_COMMENT_RE.search(line) and not _BRACE_COMMENT_ALLOWED_RE.search(line):
            if _BRACE_COMMENT_UNNAMED_NS_RE.search(line):
                msg = "unnamed namespace closing brace must use '} // un-named namespace'"
            elif _BRACE_COMMENT_NAMED_NS_RE.search(line):
                msg = ("named namespace closing brace must use '} // namespaces' "
                       "(do not repeat the namespace name)")
            else:
                msg = "end-of-brace comment is banned"
            violations.append(Violation(path, i, msg))
    return violations


# ── Check 13: double underscore in user-defined identifiers ──────────────────
# The C++ standard reserves all identifiers containing __.
# Predefined compiler macros starting with __ are permitted for use but not creation. So is a name of librdkafka's, such as
# RdKafka::ERR__TIMED_OUT or RD_KAFKA_RESP_ERR__TIMED_OUT, recognised by the library's namespace or prefix.

_DUNDER_IN_WORD_RE = re.compile(r'(?<!\bRdKafka::)\b(?!RD_KAFKA_RESP_ERR__)(\w+__\w+)\b')  # __ not at start of token
_DUNDER_PREDEFINED = frozenset({
    '__FILE__', '__LINE__', '__func__', '__FUNCTION__', '__PRETTY_FUNCTION__',
    '__cplusplus', '__GNUC__', '__GNUC_MINOR__', '__GNUC_PATCHLEVEL__',
    '__clang__', '__clang_major__', '__clang_minor__', '__clang_patchlevel__',
    '__DATE__', '__TIME__', '__STDC__', '__STDC_VERSION__',
    '__has_include', '__has_attribute', '__has_builtin', '__has_cpp_attribute',
    '__attribute__', '__builtin_expect', '__builtin_unreachable',
    '__asm__', '__volatile__', '__extension__', '__restrict',
    '__int128',
})

def check_double_underscore(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each identifier of the project's own containing a double underscore, which C++ reserves."""
    violations = []
    for i, line in enumerate(stripped, 1):
        for match in _DUNDER_IN_WORD_RE.finditer(line):
            name = match.group(1)
            if name not in _DUNDER_PREDEFINED:
                violations.append(Violation(path, i,
                    f"double underscore in identifier '{name}' "
                    f"(reserved by the C++ standard; do not create such identifiers)"))
                break
    return violations


# ── Check 14: trailing return type syntax ────────────────────────────────────

_TRAILING_RETURN_RE = re.compile(
    r'\bauto\b[^;{(=\n]*\)\s*(?:const\s*)?(?:override\s*)?->'
)

def check_trailing_return_type(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each function declared with a trailing return type, auto f() -> T, rather than T f()."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _TRAILING_RETURN_RE.search(line):
            violations.append(Violation(path, i,
                "trailing return type (auto f() ->) is banned; use traditional T f() form"))
    return violations


# ── Check 15: tabs ───────────────────────────────────────────────────────────

def check_tabs(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each tab character; indentation is spaces."""
    violations = []
    for i, line in enumerate(lines, 1):
        if '\t' in line:
            violations.append(Violation(path, i,
                "tab character used; use spaces for indentation"))
    return violations


# ── Check 16: east const (T const* / T const&) ───────────────────────────────
# West const is preferred: const T* / const T&.
# Trailing method const (void f() const) is not a violation.

_TRAILING_METHOD_CONST_RE = re.compile(r'\)\s*const\s*(?:override\s*)?(?:=\s*0\s*)?[;{]')
_EAST_CONST_RE = re.compile(r'\b(\w[\w<>:]*)\s+const\s*([*&])')

def check_east_const(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each east const, T const* or T const&, which is written const T* and const T& here."""
    violations = []
    for i, line in enumerate(stripped, 1):
        cleaned = _TRAILING_METHOD_CONST_RE.sub(') ', line)
        for match in _EAST_CONST_RE.finditer(cleaned):
            type_name = match.group(1)
            ptr_or_ref = match.group(2)
            if type_name == 'const':
                continue
            violations.append(Violation(path, i,
                f"east const: write 'const {type_name}{ptr_or_ref}', "
                f"not '{type_name} const{ptr_or_ref}'"))
            break
    return violations


# ── Check 17: static function at file scope in .cpp ──────────────────────────
# Prefer an unnamed namespace. Only checked in .cpp files.

_STATIC_FUNC_RE = re.compile(
    r'^static\s+(?!(?:constexpr|const|inline|thread_local|assert)\b)'
    r'(?:const\s+)?(\w[\w<>:]*)\s+\w+\s*\('
)

def check_static_file_scope(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each static function at file scope in a .cpp file, which belongs in an unnamed namespace."""
    if path.suffix != '.cpp':
        return []
    violations = []
    for i, line in enumerate(stripped, 1):
        if _STATIC_FUNC_RE.match(line):
            violations.append(Violation(path, i,
                "static file-scope function; "
                "prefer an unnamed namespace (namespace { ... })"))
    return violations


# ── Check 18: s_ prefix on class static members ──────────────────────────────

_S_PREFIX_RE = re.compile(r'\bstatic\s+[\w:<>]+\s+s_\w+')

def check_s_prefix_static(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each class static member named with an s_ prefix."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _S_PREFIX_RE.search(line):
            violations.append(Violation(path, i,
                "s_ prefix on static member is banned "
                "(coding rules: do not use s_ prefix for class static members)"))
    return violations


# ── Check 19: @throws in Doxygen comments (pubsub_itc_fw only) ───────────────
# Other libraries (e.g. scram_crypto) may use std::runtime_error and document
# it with @throws. The convention only applies to pubsub_itc_fw.

_DOXYGEN_THROWS_RE = re.compile(r'@throws?\b')

def check_doxygen_throws(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each @throws or @throw in the framework's Doxygen comments, which the coding rules ban."""
    if 'pubsub_itc_fw' not in path.parts:
        return []
    violations = []
    for i, line in enumerate(lines, 1):
        if _DOXYGEN_THROWS_RE.search(line):
            violations.append(Violation(path, i,
                "@throws/@throw in Doxygen comment is banned (coding rules)"))
    return violations


# ── Check 20: missing #pragma once in .hpp files ─────────────────────────────

_PRAGMA_ONCE_RE = re.compile(r'^\s*#\s*pragma\s+once\b', re.MULTILINE)

def check_pragma_once(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports a header file without #pragma once."""
    if path.suffix != '.hpp':
        return []
    full_text = ''.join(lines)
    if not _PRAGMA_ONCE_RE.search(full_text):
        return [Violation(path, 1, "#pragma once missing from header file")]
    return []


# ── Check 21: template keyword on its own line before < ─────────────────────

_TEMPLATE_SPLIT_RE = re.compile(r'\btemplate\s*$')

def check_template_on_own_line(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each template keyword left on a line of its own, apart from the < that begins its parameters."""
    violations = []
    for i, line in enumerate(stripped, 1):
        if _TEMPLATE_SPLIT_RE.search(line.rstrip()):
            violations.append(Violation(path, i,
                "template keyword on its own line; "
                "the parameter list must be on the same line: template <...>"))
    return violations


# ── Check 22: banner / divider comment lines ────────────────────────────────

# A comment whose entire body is a run of - or = (optionally spaced): a decorative
# divider. Banned by the coding rules ("no banner blocks / divider lines").
_BANNER_DIVIDER_RE = re.compile(r'^\s*//\s*[-=]{4,}\s*$')

def check_banner_dividers(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each comment that is only a row of - or = characters."""
    violations = []
    for i, line in enumerate(lines, 1):
        if _BANNER_DIVIDER_RE.match(line):
            violations.append(Violation(path, i,
                "banner / divider comment (row of - or =); delete it -- comments must not "
                "decorate or restate the code (see coding rules: no banner blocks)"))
    return violations


# ── Check 23: #include ordering (external before project) ────────────────────
# The coding rule groups includes as: external headers (C++ standard, C / POSIX
# / third-party), then the header matching the cpp, then other project headers.
# This check enforces the coarse, unambiguous part every file follows: all
# external headers must precede the project headers. It does not police the finer
# sub-order (own header first, project headers alphabetical), which the codebase
# does not apply uniformly and which would produce false positives.
#
# Classification: a project header is an angle include ending in .hpp whose top
# path element is not a third-party library shipped as .hpp. Every other angle
# include is external -- extension-less C++ standard headers, anything ending in
# .h (C / POSIX / openssl / quill / fmt), and the third-party .hpp libraries.
# Application-local headers are double-quoted (permitted by check 9), so they are
# not matched here and their own convention is untouched.
#
# Two orderings are accepted for a .cpp: external headers first then project
# headers, or the cpp's own matching header first (self-containment check) then
# external then other project headers. A leading own header is therefore skipped.
# For a FooTest.cpp the self-containment header is the header under test (Foo.hpp),
# so that is skipped too. The failure this catches is external headers split
# around the project headers, e.g. an external header left after a project header.

_INCLUDE_ANGLE_RE = re.compile(r'^\s*#\s*include\s+<([^>]*)>')
_NAMESPACE_START_RE = re.compile(r'^\s*namespace\b')
_THIRD_PARTY_HPP_ROOTS = frozenset({'toml++', 'argparse', 'cpptrace'})

def _include_is_project_header(included: str) -> bool:
    base = included.rsplit('/', 1)[-1]
    if not base.endswith('.hpp'):
        return False
    top = included.split('/', 1)[0]
    return top not in _THIRD_PARTY_HPP_ROOTS

def _leading_own_headers(path: Path) -> frozenset:
    if path.suffix != '.cpp':
        return frozenset()
    stem = path.stem
    headers = {stem + '.hpp'}
    if stem.endswith('Test'):
        headers.add(stem[:-len('Test')] + '.hpp')  # a FooTest.cpp may lead with the header under test
    return frozenset(headers)

def check_include_order(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each external header included after one of the project's own: every system, standard and third-party
    header comes first."""
    own_headers = _leading_own_headers(path)
    violations = []
    seen_any_include = False
    first_project_line = 0
    first_project_name = ''
    for i, line in enumerate(lines, 1):
        if _NAMESPACE_START_RE.match(line):
            break  # leading include region ends; later includes are conditional / mid-file
        match = _INCLUDE_ANGLE_RE.match(line)
        if match is None:
            continue
        included = match.group(1)
        is_own = included.rsplit('/', 1)[-1] in own_headers
        if not seen_any_include and is_own:
            seen_any_include = True  # leading own header is allowed to precede the external block
            continue
        seen_any_include = True
        if _include_is_project_header(included):
            if first_project_line == 0:
                first_project_line = i
                first_project_name = included
        elif first_project_line != 0:
            violations.append(Violation(path, i,
                f'#include <{included}> (an external header) is out of order; every system, standard, '
                f'and third-party header must precede the project headers, but this one follows '
                f'<{first_project_name}> included at line {first_project_line}'))
    return violations


# ── Check 24: single-argument constructor not declared explicit ──────────────
# A constructor callable with exactly one argument must be explicit so it cannot
# act as an implicit conversion. Copy and move constructors (single parameter of
# the class's own type taken by reference) are exempt: they convert nothing and
# must not be explicit. Defaulted and deleted constructors are skipped. Only
# in-class declarations are inspected; an out-of-line definition (Type::Type(...))
# never carries the explicit keyword and so never matches.

# A deliberately implicit converting constructor opts out of the explicit rule by
# carrying this marker on its declaration line or the line directly above it.
_IMPLICIT_CTOR_OK = 'implicit-ctor-ok'

# An optional alignas(...) specifier may sit between the class/struct keyword and
# the type name (struct alignas(64) Slot { ... }); skip it so the name is captured,
# not the specifier.
_CLASS_NAME_RE = re.compile(r'\b(enum\s+)?(?:class|struct)\s+(?:alignas\s*\([^)]*\)\s*)?(\w+)')

def _constructible_type_names(stripped_text: str) -> set:
    names = set()
    for match in _CLASS_NAME_RE.finditer(stripped_text):
        if match.group(1) is not None:
            continue  # enum class / enum struct is not a constructible type
        names.add(match.group(2))
    return names

def _has_top_level_comma(parameters: str) -> bool:
    depth = 0
    for character in parameters:
        if character in '([{<':
            depth += 1
        elif character in ')]}>':
            depth -= 1
        elif character == ',' and depth == 0:
            return True
    return False

def check_explicit_single_arg_ctor(path: Path, lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each constructor that can be called with one argument and is not declared explicit."""
    stripped_text = ''.join(stripped)
    type_names = _constructible_type_names(stripped_text)
    if not type_names:
        return []

    line_starts = []
    offset = 0
    for line in stripped:
        line_starts.append(offset)
        offset += len(line)

    names_pattern = '|'.join(re.escape(name) for name in sorted(type_names, key=len, reverse=True))
    ctor_re = re.compile(
        r'(?m)^[ \t]*(?:template\s*<[^;{}]*>\s*)?'
        r'((?:(?:explicit|constexpr|consteval|inline)\s+)*)'
        r'(' + names_pattern + r')\s*\(')

    violations = []
    for match in ctor_re.finditer(stripped_text):
        specifiers = match.group(1)
        if 'explicit' in specifiers:
            continue  # already explicit
        type_name = match.group(2)
        open_paren = match.end() - 1
        depth = 0
        close_paren = -1
        for index in range(open_paren, len(stripped_text)):
            character = stripped_text[index]
            if character == '(':
                depth += 1
            elif character == ')':
                depth -= 1
                if depth == 0:
                    close_paren = index
                    break
        if close_paren < 0:
            continue

        parameters = stripped_text[open_paren + 1:close_paren]
        if parameters.strip() == '' or _has_top_level_comma(parameters):
            continue  # default constructor or more than one parameter

        tail = stripped_text[close_paren + 1:close_paren + 40]
        if re.match(r'\s*=\s*(default|delete)', tail):
            continue
        if re.match(r'\s*->', tail):
            continue  # class template argument deduction guide, not a constructor

        is_copy_or_move = re.search(r'\b' + re.escape(type_name) + r'\b', parameters) is not None and '&' in parameters
        if is_copy_or_move:
            continue

        line_number = bisect.bisect_right(line_starts, match.start())
        if _IMPLICIT_CTOR_OK in lines[line_number - 1] or (line_number >= 2 and _IMPLICIT_CTOR_OK in lines[line_number - 2]):
            continue  # opted out: a deliberately implicit converting constructor

        violations.append(Violation(path, line_number,
            "single-argument constructor is not declared explicit; add explicit "
            "to prevent unintended implicit conversions (copy / move constructors are exempt). "
            f"If the implicit conversion is deliberate, mark it with a {_IMPLICIT_CTOR_OK} comment"))
    return violations


# ── Check 25: bare bool literal passed to a project function ──────────────────
# The coding rules ban passing a bare true / false at a call site when the callee
# is a project function that declares a bool parameter: the reader cannot tell
# what the flag means without opening the signature. Use a typed flag class (see
# UseHugePagesFlag) instead. The check fires only when the callee is a function
# defined in this project whose signature takes a bool -- so standard/library
# calls (an atomic store, make_tuple, a third-party setter) are never flagged,
# because they are not project functions and are not in the collected set. A
# literal counts only when it is a whole argument, delimited by ( or , on the
# left and ) or , on the right, so operands such as (x == true) are left alone. A
# bool return, local, or struct field is fine -- only flag arguments are policed.
# Test, integration-test and performance code is exempt. A genuinely unavoidable
# case can opt out with a bool-arg-ok comment on the call line.

_BOOL_LITERAL_RE = re.compile(r'\b(?:true|false)\b')
_BOOL_ARG_OK = 'bool-arg-ok'
_BOOL_LITERAL_EXEMPT_DIRS = frozenset({'tests', 'integration_tests', 'performance', 'tests_common'})
_NON_CALL_CALLEES = frozenset({
    'if', 'while', 'for', 'switch', 'catch', 'return',
    'assert', 'static_assert', 'sizeof', 'decltype', 'alignof', 'noexcept',
})
# A function signature that declares at least one bool parameter: an identifier,
# then a parenthesised list (no nested parens, no ; { }) containing a bare bool
# token. Call sites never match, since a bool argument is a value, not the type
# token bool. Populated across the whole project before the per-file checks run.
_BOOL_PARAM_FUNCTION_RE = re.compile(r'\b(\w+)\s*\(([^;{}()]*\bbool\b[^;{}()]*)\)')
_PROJECT_BOOL_PARAM_FUNCTIONS: set = set()

def _collect_bool_param_functions(files: list[Path]) -> set:
    names = set()
    for path in files:
        try:
            text = path.read_text(encoding='utf-8', errors='replace')
        except OSError:
            continue
        stripped_text = strip_comments_and_strings(text)
        for match in _BOOL_PARAM_FUNCTION_RE.finditer(stripped_text):
            name = match.group(1)
            if name not in _NON_CALL_CALLEES:
                names.add(name)
    return names

def _preceding_identifier(text: str, index: int) -> str:
    j = index - 1
    while j >= 0 and text[j] in ' \t\n':
        j -= 1
    if j >= 0 and text[j] == '>':  # step over a trailing template argument list: foo<...>(
        depth = 0
        while j >= 0:
            if text[j] == '>':
                depth += 1
            elif text[j] == '<':
                depth -= 1
                if depth == 0:
                    j -= 1
                    break
            j -= 1
        while j >= 0 and text[j] in ' \t\n':
            j -= 1
    end = j + 1
    while j >= 0 and (text[j].isalnum() or text[j] == '_'):
        j -= 1
    return text[j + 1:end]

def check_destructor_before_constructors(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Coding rule: "dtor before ctors".

    Where a class declares both a destructor and at least one constructor, the destructor
    comes first. The rule exists so a reader learns how an object is cleaned up before
    wading through however many ways it can be built, and so the ordering is one thing
    rather than a per-author preference.

    Only the declaration order within one class body is checked. Out-of-line definitions in
    a .cpp are not ordered by this rule -- there the destructor is often defaulted next to
    whatever forced it out of line.

    Deleted and defaulted constructors count: they are still constructor declarations, and
    the point is that the destructor heads the group.
    """
    stripped_text = ''.join(stripped)
    type_names = _constructible_type_names(stripped_text)
    if not type_names:
        return []

    line_starts = []
    offset = 0
    for line in stripped:
        line_starts.append(offset)
        offset += len(line)

    violations = []
    for type_name in sorted(type_names):
        escaped = re.escape(type_name)
        # A constructor declaration inside the class body: the type name, optional
        # specifiers, then an open paren. Excludes "~Name(" by requiring no leading tilde.
        ctor_re = re.compile(r'(?m)^[ \t]*(?:(?:explicit|constexpr|consteval|inline)\s+)*(?<![~\w])' + escaped + r'\s*\(')
        destructor_re = re.compile(r'(?m)^[ \t]*(?:(?:virtual|constexpr|inline)\s+)*~\s*' + escaped + r'\s*\(')

        destructor = destructor_re.search(stripped_text)
        if destructor is None:
            continue

        first_ctor = ctor_re.search(stripped_text)
        if first_ctor is None or first_ctor.start() > destructor.start():
            continue

        # An out-of-line definition writes "Name::Name(", which the constructor pattern
        # above would not match because of the "::". Nothing more to exclude here.
        line_number = bisect.bisect_right(line_starts, destructor.start())
        constructor_line = bisect.bisect_right(line_starts, first_ctor.start())
        violations.append(Violation(path, line_number,
                                    f"destructor of '{type_name}' is declared after its constructor on line "
                                    f"{constructor_line}; the coding rules require the destructor first"))
    return violations


def check_bool_literal_argument(path: Path, lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each bare true or false passed to one of the project's functions that takes a bool, whose meaning the
    reader cannot see at the call."""
    if _BOOL_LITERAL_EXEMPT_DIRS & set(path.parts):
        return []
    stripped_text = ''.join(stripped)
    length = len(stripped_text)

    line_starts = []
    offset = 0
    for line in stripped:
        line_starts.append(offset)
        offset += len(line)

    violations = []
    for match in _BOOL_LITERAL_RE.finditer(stripped_text):
        start = match.start()
        stop = match.end()

        left = start - 1
        while left >= 0 and stripped_text[left] in ' \t\n':
            left -= 1
        if left < 0 or stripped_text[left] not in '(,':
            continue  # not the first token of an argument

        right = stop
        while right < length and stripped_text[right] in ' \t\n':
            right += 1
        if right >= length or stripped_text[right] not in ',)':
            continue  # literal is part of a larger expression, not a bare argument

        depth = 0
        enclosing = ''
        enclosing_pos = -1
        scan = start - 1
        while scan >= 0:
            character = stripped_text[scan]
            if character in ')]}':
                depth += 1
            elif character in '([{':
                if depth == 0:
                    enclosing = character
                    enclosing_pos = scan
                    break
                depth -= 1
            scan -= 1
        if enclosing != '(':
            continue  # brace / bracket initialisation, not a call

        callee = _preceding_identifier(stripped_text, enclosing_pos)
        if callee not in _PROJECT_BOOL_PARAM_FUNCTIONS:
            continue  # not a project function that declares a bool parameter

        line_number = bisect.bisect_right(line_starts, start)
        if _BOOL_ARG_OK in lines[line_number - 1]:
            continue  # opted out: a genuinely unavoidable bool literal

        violations.append(Violation(path, line_number,
            f"bare '{match.group(0)}' passed to project function '{callee}(...)' which takes a bool "
            f"parameter; the call site cannot convey what it means -- give the parameter a typed flag "
            f"class (see UseHugePagesFlag), or mark a genuinely unavoidable case with a {_BOOL_ARG_OK} comment"))
    return violations


# ── Registry ─────────────────────────────────────────────────────────────────

# A fixed-size char/uint8_t buffer declaration, capturing the variable name. Matches
# both C arrays (char buf[N]) and std::array<char, N> buf (value, not reference/param).
_FIXED_BYTE_BUFFER_DECL = re.compile(
    r'\b(?:char|uint8_t|std::uint8_t)\s+(\w+)\s*\['
    r'|std::array\s*<\s*(?:char|uint8_t|std::uint8_t)\s*,[^>]*>\s+(\w+)\s*[;{=]')

# A message-encoding sink: a fixed buffer handed to any of these is the fragile pattern.
_ENCODE_SINK = re.compile(r'\b(?:encode|FixMessageWriter|serialise)\b')


def check_fixed_encode_buffer(path: Path, lines: list[str], stripped: list[str]) -> list[Violation]:
    """Flag a fixed-size byte/char buffer fed to a message encoder/writer.

    A variable-length message encoded into a fixed buffer silently drops or truncates on
    overflow. Use measure-then-fit or grow-and-retry with a reusable buffer instead.
    Scoped to production code (tests/benchmarks legitimately build fixed sample messages);
    annotate a deliberate exception with a 'fixed-buffer-ok' comment on the decl or use.
    """
    parts = set(path.parts)
    if parts & {'tests', 'tests_common', 'performance'} or path.name.endswith('Test.cpp'):
        return []
    violations: list[Violation] = []
    count = len(stripped)
    for i, line in enumerate(stripped):
        match = _FIXED_BYTE_BUFFER_DECL.search(line)
        if not match:
            continue
        name = match.group(1) or match.group(2)
        if not name:
            continue
        for j in range(i, min(i + 10, count)):
            probe = stripped[j]
            if name in re.split(r'\W+', probe) and _ENCODE_SINK.search(probe):
                if 'fixed-buffer-ok' in lines[i] or 'fixed-buffer-ok' in lines[j]:
                    break
                violations.append(Violation(path, i + 1,
                    f"fixed-size buffer '{name}' fed to a message encoder/writer; "
                    "use measure-then-fit or grow-and-retry with a reusable buffer "
                    "(a fixed cap silently drops an over-large message)"))
                break
    return violations


# ── Check 26: printf family ───────────────────────────────────────────────────

# Matched against the comment- and string-stripped text, so prose describing snprintf's
# contract (BumpAllocator's measuring mode documents itself that way) is not a violation.
# Only a call is: the name must be followed by an opening parenthesis.
_PRINTF_FAMILY_RE = re.compile(
    r'\b(?:std::)?(printf|fprintf|sprintf|snprintf|vprintf|vfprintf|vsprintf|vsnprintf)\s*\(')

def check_printf_family(path: Path, lines: list[str], stripped: list[str]) -> list[Violation]:
    """Flag any use of the printf family; fmt does the same job type-safely.

    printf format strings are unchecked against their arguments, so a mismatch is undefined
    behaviour rather than a diagnostic -- and every string_view argument needs a hand-written
    static_cast<int>(x.size()), x.data() pair that a refactor can silently break. gcc's
    -Wformat-truncation also rejects deliberate truncation, which cost a release.

    Use fmt::format_to / fmt::format_to_n into a caller-supplied or reusable buffer on any
    path where allocation matters, fmt::print to write straight to a stream, and fmt::format
    only where a returned std::string is wanted anyway.

    The one place neither is allowed is an async-signal-safe context -- a signal handler --
    where fmt and printf are equally unsafe and write(2) on a pre-formatted buffer is the
    only correct answer. Annotate such a use with 'signal-safe-ok' to accept it here.
    """
    violations: list[Violation] = []
    for i, line in enumerate(stripped):
        match = _PRINTF_FAMILY_RE.search(line)
        if not match:
            continue
        if 'signal-safe-ok' in lines[i]:
            continue
        name = match.group(1)
        violations.append(Violation(path, i + 1,
            f"'{name}' is banned; use fmt (format_to_n into a caller buffer, print to a "
            "stream, or format where a std::string is wanted). In a signal handler use "
            "write(2) -- neither printf nor fmt is async-signal-safe -- and mark it "
            "'signal-safe-ok'"))
    return violations


_NAMESPACE_RE = re.compile(r'^\s*namespace\s+([A-Za-z_][A-Za-z0-9_:]*)\s*\{', re.MULTILINE)


def check_namespace_matches_directory(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """A header's namespace must match the directory it lives in, under the include root.

    A header at include/pubsub_itc_fw/Foo.hpp declares namespace pubsub_itc_fw; one at
    include/pubsub_itc_fw/bar/Foo.hpp declares namespace pubsub_itc_fw::bar. A file may nest a
    detail namespace inside that (pubsub_itc_fw::logging_help in pubsub_itc_fw/LoggingMacros.hpp)
    but may not sit in one that is narrower than, or unrelated to, where it lives.

    WHY THIS IS A RULE HERE. C++ places no relationship at all between a namespace and a file's
    location, and the language's own libraries do not maintain one -- namespaces were introduced
    to stop common symbol names colliding between libraries, and that is all they are required
    to do. The consequence is that a qualified name tells a reader nothing about where to look.

    This project deliberately adopts Java's arrangement instead: packages mirror directories, so
    a name locates a file and a file predicts a name. That property is worth more than the
    freedom being given up, and it only holds if it holds everywhere, which is why it is checked
    rather than asked for.

    Missed once: FileSystemUtils.hpp sat in include/pubsub_itc_fw/utils/ declaring namespace
    pubsub_itc_fw, while SimpleSpan.hpp beside it declared pubsub_itc_fw::utils. Both compiled,
    both looked reasonable in isolation, and nothing compared them. This is that comparison. It
    also found five headers in tests_common/ using three different namespaces between them.
    """
    violations: list[Violation] = []
    if path.suffix != '.hpp':
        return violations

    parts = path.parts
    if 'include' not in parts:
        return violations
    after_include = parts[parts.index('include') + 1:-1]
    if not after_include:
        return violations

    expected = '::'.join(after_include)
    declared = [m.group(1) for m in _NAMESPACE_RE.finditer(''.join(stripped))]
    if not declared:
        return violations

    # Nested single-name namespaces are one declaration each; the outermost run is what the
    # file's own scope is. Compare against the qualified form and against that run.
    # The namespace must be the directory's, or nested inside it: a file may declare a detail
    # namespace of its own (pubsub_itc_fw::logging_help in pubsub_itc_fw/LoggingMacros.hpp) but
    # may not sit in a namespace narrower than, or unrelated to, where it lives.
    joined = '::'.join(declared[:len(after_include)])
    if any(name == expected or name.startswith(expected + '::') for name in declared) or expected == joined:
        return violations

    line_number = 1
    for index, line in enumerate(stripped, start=1):
        if _NAMESPACE_RE.match(line):
            line_number = index
            break
    return [Violation(path, line_number,
                      f"namespace [{declared[0]}] does not match the directory [{expected}]; a header's namespace must "
                      f"mirror its path under include/ (see coding rules: namespaces mirror directories)")]


# ── Check 27: a Doxygen block is preceded by a blank line ────────────────────
#
# A /** block that butts straight up against the declaration above it reads as a
# trailing comment on that declaration rather than as documentation of the next
# one, and the two run together on the page. A single blank line separates them.
#
# Exempted, because there is nothing to separate the block from: the first line
# of a file, the first thing inside a scope that has just been opened, and the
# first member after an access label. That is the convention the codebase
# already follows -- of the blocks with a non-blank line above them, all but a
# handful are one of those two cases, so requiring a blank line there would be
# a new rule rather than the one being written down.

_DOXYGEN_BLOCK_START_RE = re.compile(r'^\s*/\*\*')
_ACCESS_LABEL_RE = re.compile(r'^\s*(public|private|protected)\s*:\s*$')


def check_doxygen_blank_line(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """Reports each Doxygen comment block not preceded by a blank line."""
    violations = []
    for i, line in enumerate(lines):
        if i == 0 or not _DOXYGEN_BLOCK_START_RE.match(line):
            continue
        previous = lines[i - 1].rstrip()
        if previous.strip() == '':
            continue
        if _ACCESS_LABEL_RE.match(previous) or previous.endswith('{'):
            continue
        violations.append(Violation(path, i + 1, "Doxygen comment block must be preceded by a blank line"))
    return violations


# ── Checks 28 and 29: locks and raw threads in venue code ────────────────────
#
# Principle F2 in docs/design_principles.md: an order-handling thread never takes a lock. A lock
# means a mutex of any kind, a lock guard, a condition variable, a semaphore, a file lock or
# std::call_once. Every lock in venue code must appear in _PERMITTED_LOCKS below, which says why it
# is allowed. Most entries are allowed for good: code that runs only at start-up or shutdown, on a
# thread that handles no orders, or on an error path. The rest are breaches of F2, each naming the
# bug that records it; when the bug is fixed, its entry is deleted, and the check then fails if the
# lock is still there.
#
# Each entry names what it permits. In a .cpp file, a name of the form Class::function permits every
# lock in that function. Any other name, in a .cpp or a .hpp file, permits a line holding a lock that
# also holds that word: usually the mutex member, for example mutex_. An entry may not cover a whole
# file, so that a lock added to a file already in the table is checked like a lock anywhere else.
#
# A loop that waits for another thread is also a lock under F2, and cannot be found this way.

_VENUE_CODE_EXEMPT_DIRS = ('/tests/', '/integration_tests/', '/performance/', '/tools/', '/tests_common/')

_LOCK_RE = re.compile(
    r'\bstd::(?:recursive_|timed_|shared_|recursive_timed_|shared_timed_)?mutex\b'
    r'|\bstd::(?:lock_guard|unique_lock|scoped_lock|shared_lock)\b'
    r'|\bstd::condition_variable(?:_any)?\b'
    r'|\bstd::(?:counting|binary)_semaphore\b'
    r'|\bstd::(?:latch|barrier)\b'
    r'|\bstd::call_once\b'
    r'|\bpthread_(?:mutex|cond|rwlock|spin)_\w+'
    r'|\bsem_(?:wait|timedwait|trywait|post)\s*\('
    r'|\bflock\s*\(')

_START_UP_AND_SHUTDOWN = 'runs only at start-up or shutdown'
_NOT_ORDER_HANDLING = 'taken only on a thread that handles no orders'
_ERROR_PATH = 'taken only on an error path'
_FOR_TESTS_ONLY = 'in the external messaging implementation for tests, which no deployed environment uses'

# Each entry: (path relative to the project root, where, why). For a .cpp file, `where` is the
# function holding the lock, as Class::function. For a header, `where` is a name that appears on
# the line, or '*' for every lock in the file. `why` is one of the reasons above, or, for a
# breach, a sentence naming the bug that records it.
_PERMITTED_LOCKS = [
    # The reactor's registry of threads: filled at start-up and emptied at shutdown.
    ('libraries/pubsub_itc_fw/include/pubsub_itc_fw/Reactor.hpp', 'thread_registry_mutex_', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/Reactor.cpp', 'Reactor::register_thread', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/Reactor.cpp', 'Reactor::initialize_threads', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/Reactor.cpp', 'Reactor::broadcast_reactor_event', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/Reactor.cpp', 'Reactor::wait_for_all_threads', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/Reactor.cpp', 'Reactor::finalize_threads_after_shutdown', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/Reactor.cpp', 'Reactor::handle_sigterm_and_singint', _START_UP_AND_SHUTDOWN),
    # Memory pools.
    ('libraries/pubsub_itc_fw/include/pubsub_itc_fw/ExpandablePoolAllocator.hpp', 'callback_mutex_', _ERROR_PATH),
    # Metrics: registration happens at start-up, and the scrape runs on the endpoint's own thread.
    ('libraries/pubsub_itc_fw/include/pubsub_itc_fw/PrometheusEndpoint.hpp', 'mutex_', _NOT_ORDER_HANDLING),
    ('libraries/pubsub_itc_fw/src/PrometheusEndpoint.cpp', 'PrometheusEndpoint::exposition_text', _NOT_ORDER_HANDLING),
    ('libraries/pubsub_itc_fw/src/PrometheusEndpoint.cpp', 'PrometheusEndpoint::register_counter', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/PrometheusEndpoint.cpp', 'PrometheusEndpoint::register_gauge', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/src/PrometheusEndpoint.cpp', 'PrometheusEndpoint::register_histogram', _START_UP_AND_SHUTDOWN),
    ('libraries/pubsub_itc_fw/include/pubsub_itc_fw/SingleWriterHistogramRegistry.hpp', 'registration_mutex_', _NOT_ORDER_HANDLING),
    ('libraries/pubsub_itc_fw/src/SingleWriterHistogramRegistry.cpp', 'SingleWriterHistogramRegistry::Collect',
     _NOT_ORDER_HANDLING),
    # Start-up only.
    ('libraries/pubsub_itc_fw/include/pubsub_itc_fw/FileLock.hpp', 'flock', _START_UP_AND_SHUTDOWN),
    # Taken when a program opens its log, its WAL or its open orders, and let go when it closes them. It never waits.
    ('libraries/pubsub_itc_fw/src/ExclusiveUse.cpp', 'flock', _START_UP_AND_SHUTDOWN),
    # The logging library's backend thread is started once, when the first logger is created.
    ('libraries/pubsub_itc_fw/src/QuillLogger.cpp', 'backend_started', _START_UP_AND_SHUTDOWN),
    # The implementation of external messaging for tests, which a test, the program's thread and the producer's thread all use.
    ('libraries/external_messaging/TestMessagingSystem.hpp', 'mutex_', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.hpp', 'changed_', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::set_handling', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::fail_message', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::refuse_next_publish', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::disconnect', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::connect', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::add_stored', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::given', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::stored', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::producers', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::most_producers_at_once', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestMessagingSystem.cpp', 'TestMessagingSystem::wait_until_stored', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestProducer.cpp', 'stopping_lock', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestProducer.cpp', 'TestProducer::publish', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestProducer.cpp', 'TestProducer::request_last_stored_event', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestProducer.cpp', 'TestProducer::start_producer', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestProducer.cpp', 'TestProducer::only_read', _FOR_TESTS_ONLY),
    ('libraries/external_messaging/TestProducer.cpp', 'TestProducer::run', _FOR_TESTS_ONLY),
]

# Entries of _PERMITTED_LOCKS that matched at least one lock in this run, so that an entry left behind
# after its lock was removed can be reported (see report_unused_permitted_locks).
_USED_PERMITTED_LOCKS: set = set()

_FUNCTION_DEFINITION_RE = re.compile(r'^[A-Za-z_][\w:<>,\s\*&]*?\b(\w+::~?\w+)\s*\(')


def _is_venue_code(path: Path) -> bool:
    text = path.as_posix()
    return not any(part in text for part in _VENUE_CODE_EXEMPT_DIRS)


def _relative_to_project(path: Path) -> str:
    text = path.resolve().as_posix()
    root = Path(__file__).resolve().parent.parent.as_posix() + '/'
    return text[len(root):] if text.startswith(root) else path.as_posix()


def _valgrind_only_lines(lines: list[str]) -> set:
    """Line indices compiled only when USING_VALGRIND or VALGRIND_BUILD is defined: the instrumented
    builds, which replace lock-free structures with simpler locked ones (the memory pool in Valgrind and
    ThreadSanitizer builds, the message queue in Valgrind builds only)."""
    result: set = set()
    stack: list[str] = []  # one entry per open #if: 'valgrind', 'not_valgrind' or 'other'
    for i, line in enumerate(lines):
        directive = line.strip()
        if directive.startswith(('#ifdef USING_VALGRIND', '#if defined(USING_VALGRIND)', '#ifdef VALGRIND_BUILD', '#if defined(VALGRIND_BUILD)')):
            stack.append('valgrind')
            continue
        if directive.startswith('#if'):
            stack.append('other')
            continue
        if directive.startswith('#else') and stack:
            if stack[-1] == 'valgrind':
                stack[-1] = 'not_valgrind'
            continue
        if directive.startswith('#endif') and stack:
            stack.pop()
            continue
        if 'valgrind' in stack:
            result.add(i)
    return result


def check_locks(path: Path, lines: list[str], stripped: list[str]) -> list[Violation]:
    """Flag a lock in venue code that _PERMITTED_LOCKS does not list (principle F2)."""
    if not _is_venue_code(path):
        return []
    relative = _relative_to_project(path)
    entries = [(where, why) for entry_path, where, why in _PERMITTED_LOCKS if entry_path == relative]
    valgrind_only = _valgrind_only_lines(lines)
    violations: list[Violation] = []
    function = None
    for i, line in enumerate(stripped):
        definition = _FUNCTION_DEFINITION_RE.match(line)
        if definition and path.suffix == '.cpp':
            function = definition.group(1)
        if not _LOCK_RE.search(line) or i in valgrind_only:
            continue
        permitted = False
        for where, _why in entries:
            if path.suffix == '.cpp' and '::' in where:
                permitted = function == where
            else:
                permitted = re.search(r'\b' + re.escape(where) + r'\b', line) is not None
            if permitted:
                _USED_PERMITTED_LOCKS.add((relative, where))
                break
        if not permitted:
            place = f" in {function}" if path.suffix == '.cpp' and function else ''
            violations.append(Violation(path, i + 1,
                f"a lock{place} that is not in _PERMITTED_LOCKS in scripts/check_standards.py. Principle F2: an "
                "order-handling thread never takes a lock. If this lock is taken only at start-up or shutdown, only "
                "on a thread that handles no orders, or only on an error path, add it to the table with that reason; "
                "otherwise do not add the lock"))
    return violations


def report_whole_file_permitted_locks() -> list[str]:
    """Entries of _PERMITTED_LOCKS that name no lock or function. An entry must say which lock or function it
    permits, so that a new lock added to the same file is checked like a lock anywhere else."""
    return [f"scripts/check_standards.py: _PERMITTED_LOCKS has an entry for {entry_path} that names no lock or function "
            f"('{where}'); name the member, variable or Class::function that holds the lock"
            for entry_path, where, _why in _PERMITTED_LOCKS if not re.fullmatch(r'\w+(::~?\w+)?', where)]


def report_names_with_white_space(root: Path) -> list[str]:
    """Each file in the git work tree at @p root whose name, or the name of a directory above it, contains a space or any
    other white space character: every file git tracks, and every new file it would add, leaving out those .gitignore
    ignores. Such a name has to be quoted wherever it is used in a shell, and a file name pattern expands to it as two
    or more words, so no file or directory of the project may have one. Nothing is reported where git cannot list the
    files, as on a machine with an installed release and no repository."""
    listed = subprocess.run(['git', '-C', str(root), 'ls-files', '-z', '--cached', '--others', '--exclude-standard'],
                            capture_output=True, check=False)
    if listed.returncode != 0:
        return []
    names = sorted({name for name in listed.stdout.decode('utf-8', errors='replace').split('\0') if re.search(r'\s', name)})
    return [f"{name}: the name contains white space; no file or directory name may contain a space or any other white space "
            "character" for name in names]


def report_unused_permitted_locks() -> list[str]:
    """Entries of _PERMITTED_LOCKS that matched no lock anywhere. Run only on the whole tree: an entry whose lock
    has been removed must be deleted, so that the table never lists a breach that no longer exists."""
    return [f"scripts/check_standards.py: _PERMITTED_LOCKS lists {where} in {entry_path} ({why}), and no lock "
            "there matches it any more; delete the entry"
            for entry_path, where, why in _PERMITTED_LOCKS if (entry_path, where) not in _USED_PERMITTED_LOCKS]


_RAW_THREAD_RE = re.compile(r'\bstd::thread\b(?!\s*::)')


# ── Check: uses of the shared memory of a ring buffer ─────────────────────────

_SHARED_MEMORY_USE_RE = re.compile(r'(\w+)\s*(?:\.|->)\s*(?:load|store|exchange|compare_exchange_\w+|fetch_\w+)\s*\(')
_SHARED_MEMORY_FILES = ('SharedRingBufferReader.hpp', 'SharedRingBufferWriter.hpp')


def check_shared_memory_uses(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports a use of a ring buffer's shared memory that no test can act before.

    SharedRingBufferEveryOrderTest tries every order of the uses, by acting before each. It can only do so for the uses that go
    through the functions load, store and exchange of the class, whose parameter is named shared.
    """
    if path.name not in _SHARED_MEMORY_FILES:
        return []
    return [Violation(path, number,
                      "the shared memory is used other than through the class's own load, store or exchange, so "
                      "SharedRingBufferEveryOrderTest cannot act before it")
            for number, line in enumerate(stripped, 1)
            if any(match.group(1) != 'shared' for match in _SHARED_MEMORY_USE_RE.finditer(line)) or re.search(r'[\])]\s*\.\s*(?:load|store)\s*\(', line)]


def check_raw_thread(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Flag a raw std::thread in venue code (principle F8): only ThreadWithJoinTimeout can be joined with a
    timeout at shutdown. Threads that third-party libraries create for themselves are not affected."""
    if not _is_venue_code(path):
        return []
    violations: list[Violation] = []
    for i, line in enumerate(stripped):
        if _RAW_THREAD_RE.search(line):
            violations.append(Violation(path, i + 1,
                "a raw std::thread in venue code; create threads through ThreadWithJoinTimeout, which can be joined "
                "with a timeout at shutdown (principle F8)"))
    return violations


# ── Check 30: reads of the WAL in the sequencer ──────────────────────────────
#
# Principle F4 in docs/design_principles.md: no catch-up runs on the thread that sequences orders. Every
# component that follows the sequencer's WAL is served by the library's reading thread, which runs on a thread
# of its own (docs/availability/following_the_wal.md). This check stops a new read of the WAL appearing in the
# sequencer, where it would run on the sequencer's own thread. Every read must be listed in
# _PERMITTED_WAL_READS below, which says why it is allowed, as _PERMITTED_LOCKS does for locks.
#
# A read of the WAL is a use of anything listed in _WAL_READERS: the library's classes that read the WAL, and
# the sequencer's own functions and members that read it with one of them. Listing the sequencer's own as well
# means that a new call to a function that already reads the WAL is caught, not only a new use of a library
# class. A function or member added to the sequencer that reads the WAL must be added to _WAL_READERS, so that
# each place it is used is checked too. The library itself is not checked: its reading thread is where reads
# are meant to be.
#
# Each entry of _PERMITTED_WAL_READS names what it permits, in the same way as _PERMITTED_LOCKS: in a .cpp
# file, Class::function permits every read in that function; any other name permits a line holding that word.

_WAL_READ_DIRS = ('applications/sequencer/',)

# (pattern, what it is). Only lines of code count: comments, strings and #include lines are ignored.
_WAL_READERS = [
    (r'\bWalReader\b', 'the library class that reads every record of the WAL from a position'),
    (r'\bWalCursor\b', 'the library class that reads the WAL one record at a time'),
    (r'\bWalHandedOverFollowers\b', 'the library class that reads committed records back for followers already handed over'),
    (r'\bhanded_over_publishers_->send_to(?:_all)?\b', 'the member of ServingWalFollowers holding a WalHandedOverFollowers, sending records it reads'),
    (r'\bhanded_over_engines_->send_to(?:_all)?\b', 'the member of ServingWalFollowers holding a WalHandedOverFollowers, sending records it reads'),
    (r'\b(?:holds|find|look_up)_command\s*\(',
     'the replicated WAL\'s check of whether, and where, it holds a command, which reads one record, or searches the WAL'),
    (r'\border_has_cancel\s*\(', 'the replicated WAL\'s check of whether an order already has a cancel, which reads the order\'s one record'),
    (r'\bcommand_in_wal_at\s*\(', 'the sequencer function that reads one record back from the WAL on its own thread'),
    (r'\breport_at\s*\(', 'the sequencer function that reads the one record where the WAL noted the answer to a command'),
]
_WAL_READER_RES = [re.compile(pattern) for pattern, _what in _WAL_READERS]

_ANSWER_FROM_WAL = ('the answer to a command sent again whose original the WAL holds: one record, read where the WAL noted the '
                    'first report answering it, for a recent command; for one older than the WAL remembers, a read forward from '
                    'the original, through committed records only and at most 4,096 of them '
                    '(docs/availability/one_check_against_sequencing_twice.md, section 3.3; BUG-0260)')
_DUPLICATE_CHECK = ('the check against sequencing a command twice: normally one record read at the position the record of '
                    'identifiers gives, and a search only in the rare cases docs/availability/one_check_against_sequencing_twice.md, '
                    'section 3.2, lists')
_SECOND_CANCEL = ('whether an order already has a cancel, for a cancel the WAL does not hold: one record, the order\'s, read at the '
                  'position the record of identifiers gives, only when the order is marked as having a cancel '
                  '(docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2)')
_PUBLISHERS = ('a record sent to a publisher already handed over, read back moments after it was written, once '
               'whatever the number of publishers: BUG-0171')
_FOLLOWER_ENGINES = ('a record sent to a matching engine that follows the WAL, already handed over, read back moments after '
                     'it was written, as for the publishers: docs/availability/both_engines_apply_the_wal.md, section 2.1')
_VOID_REQUEST = ('one record, for a request to void the command a matching engine died applying, acted on only while no other '
                 'engine leads, so while no engine is trading: docs/availability/voided_commands.md, section 4.3')
_DEFINITION = 'where the reader itself is declared or defined; each use of it is checked where it is used'

# Each entry: (path relative to the project root, where, why), as for _PERMITTED_LOCKS.
_PERMITTED_WAL_READS = [
    ('applications/sequencer/SequencerThread.cpp', 'HaltLinks::command_in_wal_at', _VOID_REQUEST),
    ('applications/sequencer/SequencerThread.cpp', 'SequencerThread::command_in_wal_at', _VOID_REQUEST),
    ('applications/sequencer/SequencerThread.hpp', 'command_in_wal_at', _DEFINITION),
    ('applications/sequencer/HaltAndVoidRequests.cpp', 'HaltAndVoidRequests::void_request', _VOID_REQUEST),
    ('applications/sequencer/HaltAndVoidRequests.hpp', 'command_in_wal_at', _DEFINITION),
    ('applications/sequencer/ServingWalFollowers.cpp', 'ServingWalFollowers::send_committed_to_publishers', _PUBLISHERS),
    ('applications/sequencer/ServingWalFollowers.cpp', 'ServingWalFollowers::send_released_to_follower_engines', _FOLLOWER_ENGINES),
    ('applications/sequencer/ServingWalFollowers.hpp', 'handed_over_engines_', _DEFINITION),
    ('applications/sequencer/CommandChecks.cpp', 'CommandChecks::find', _DUPLICATE_CHECK),
    ('applications/sequencer/CommandChecks.cpp', 'CommandChecks::is_second_cancel', _SECOND_CANCEL),
    ('applications/sequencer/CommandChecks.hpp', 'look_up_command', _DEFINITION),
    ('applications/sequencer/CommandChecks.hpp', 'order_has_cancel', _DEFINITION),
    ('applications/sequencer/SequencerThread.cpp', 'CommandLinks::look_up_command', _DUPLICATE_CHECK),
    ('applications/sequencer/SequencerThread.cpp', 'CommandLinks::order_has_cancel', _SECOND_CANCEL),
    ('applications/sequencer/SequencerThread.hpp', 'look_up_command', _DEFINITION),
    ('applications/sequencer/SequencerThread.hpp', 'order_has_cancel', _DEFINITION),
    ('applications/sequencer/SequencerThread.cpp', 'SequencerThread::first_report_answering', _ANSWER_FROM_WAL),
    ('applications/sequencer/SequencerThread.cpp', 'SequencerThread::report_at', _ANSWER_FROM_WAL),
    ('applications/sequencer/SequencerThread.hpp', 'report_at', _DEFINITION),
    ('applications/sequencer/ServingWalFollowers.hpp', 'handed_over_publishers_', _DEFINITION),
]

# Entries of _PERMITTED_WAL_READS that matched at least one read in this run (see report_unused_permitted_wal_reads).
_USED_PERMITTED_WAL_READS: set = set()


def check_wal_reads(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Flag a read of the WAL in the sequencer that _PERMITTED_WAL_READS does not list (principle F4)."""
    relative = _relative_to_project(path)
    if not _is_venue_code(path) or not relative.startswith(_WAL_READ_DIRS):
        return []
    entries = [where for entry_path, where, _why in _PERMITTED_WAL_READS if entry_path == relative]
    violations: list[Violation] = []
    function = None
    for i, line in enumerate(stripped):
        definition = _FUNCTION_DEFINITION_RE.match(line)
        if definition and path.suffix == '.cpp':
            function = definition.group(1)
        if line.lstrip().startswith('#include') or not any(reader.search(line) for reader in _WAL_READER_RES):
            continue
        permitted = False
        for where in entries:
            if path.suffix == '.cpp' and '::' in where:
                permitted = function == where
            else:
                permitted = re.search(r'\b' + re.escape(where) + r'\b', line) is not None
            if permitted:
                _USED_PERMITTED_WAL_READS.add((relative, where))
                break
        if not permitted:
            place = f" in {function}" if path.suffix == '.cpp' and function else ''
            violations.append(Violation(path, i + 1,
                f"a read of the WAL{place} that is not in _PERMITTED_WAL_READS in scripts/check_standards.py. Principle F4: "
                "no catch-up runs on the thread that sequences orders. Have the library's reading thread serve the follower "
                "(WalFollowerService, docs/availability/following_the_wal.md) instead of reading the WAL here"))
    return violations


def report_unused_permitted_wal_reads() -> list[str]:
    """Entries of _PERMITTED_WAL_READS that matched no read anywhere. Run only on the whole tree: an entry whose read
    has been removed must be deleted, so that the table never permits a read that no longer exists."""
    return [f"scripts/check_standards.py: _PERMITTED_WAL_READS lists {where} in {entry_path} ({why}), and no read of "
            "the WAL there matches it any more; delete the entry"
            for entry_path, where, why in _PERMITTED_WAL_READS if (entry_path, where) not in _USED_PERMITTED_WAL_READS]


# ── Check 31: digit separators in large decimal integer literals ─────────────────
# A decimal integer literal of five digits or more is written with digit separators, a quote mark between each group
# of three digits counted from the right: 123'456'789, 65'536, 10'000. Four digits or fewer, as in 1024 or 4096, are
# written without. Hexadecimal, binary and octal literals, and floating-point numbers, are left as they are. Read from
# the comment- and string-stripped text, so that a number in a comment or a string is never counted.

_NUMBER_TOKEN_RE = re.compile(r"(?<![\w.'])[0-9][0-9A-Za-z_'.]*")
_DECIMAL_INTEGER_RE = re.compile(r"([1-9][0-9']*)([A-Za-z_]\w*)?")


def large_decimal_literals(stripped_line: str) -> list[tuple[int, str, str]]:
    """Each decimal integer literal on a stripped line that breaks check 31, as (column, digits as written, digits as
    they should be). The column is where the digits start; the digits exclude any suffix such as u, ULL or _ms."""
    found = []
    for match in _NUMBER_TOKEN_RE.finditer(stripped_line):
        token = match.group(0)
        if token[:2] in ('0x', '0X', '0b', '0B') or token.startswith('0') or '.' in token:
            continue
        decimal = _DECIMAL_INTEGER_RE.fullmatch(token)
        if decimal is None:
            continue
        written = decimal.group(1)
        suffix = decimal.group(2) or ''
        if suffix[:1] in ('e', 'E') and suffix[1:2].isdigit():
            continue  # an exponent: a floating-point number
        digits = written.replace("'", '')
        if written.endswith("'"):
            continue
        groups = []
        remaining = digits
        while len(remaining) > 3:
            groups.insert(0, remaining[-3:])
            remaining = remaining[:-3]
        groups.insert(0, remaining)
        wanted = "'".join(groups) if len(digits) >= 5 else digits
        if written != wanted:
            found.append((match.start(), written, wanted))
    return found


def check_digit_separators(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Reports each decimal integer literal of five digits or more written without digit separators."""
    violations = []
    for i, line in enumerate(stripped, 1):
        for _column, written, wanted in large_decimal_literals(line):
            violations.append(Violation(path, i, f"decimal literal {written} is written {wanted}: a literal of five digits or more is "
                                                 "grouped in threes with digit separators, and one of four or fewer is not"))
    return violations


# ── Copyright and licence: the two lines at the top of every C++ and Java file ──

_COPYRIGHT_LINES = ("// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.\n", "// SPDX-License-Identifier: Apache-2.0\n")
_PYTHON_COPYRIGHT_LINES = ("# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.\n", "# SPDX-License-Identifier: Apache-2.0\n")


def check_copyright_and_licence(path: Path, lines: list[str], _stripped: list[str]) -> list[Violation]:
    """The copyright and licence lines, exactly, at the top of the file (coding-rules-for-ai-chatbots.txt): the first two
    lines; in a C++ header the two after #pragma once and a blank line; in Python, as # comments, the two after the
    #! line and an encoding line, when the file has them. The same rule for C++, Java and Python."""
    wanted = _COPYRIGHT_LINES
    if path.suffix == '.py':
        wanted = _PYTHON_COPYRIGHT_LINES
        first = 1 if lines[:1] and lines[0].startswith('#!') else 0
        if len(lines) > first and re.match(r'^#.*coding[:=]', lines[first]):
            first += 1
        where = "after its first line" if first else "as its first two lines"
    else:
        first = 2 if path.suffix == '.hpp' and lines[:1] == ['#pragma once\n'] else 0
        where = "after '#pragma once' and a blank line" if first else "as its first two lines"
    if tuple(lines[first:first + 2]) == wanted:
        return []
    return [Violation(path, first + 1, f"the copyright and licence lines are missing; the file must start with them {where}: "
                                       f"'{wanted[0].strip()}' and '{wanted[1].strip()}'")]


# ── Check 32: logging in a destructor ─────────────────────────────────────────

# A destructor's body: either "Name::~Name(...) ... {" out of line, or "~Name(...) ... {" inside a class.
_DESTRUCTOR_BODY_RE = re.compile(r'(?:\b(\w+)\s*::\s*)?~\s*(\w+)\s*\(\s*\)[^;{]*\{')
# The project's two logging macros, and Quill's own macros, which all begin with LOG_.
_LOGGING_CALL_RE = re.compile(r'\b(?:PUBSUB_LOG|PUBSUB_LOG_STR|LOG_[A-Z0-9_]+)\s*\(')

def check_logging_in_destructor(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Coding rule: no use of the logger in a destructor.

    When a destructor runs, the logger it would use may already have been destroyed: the order in which separate
    objects are destroyed is not something a destructor can rely on, and Quill's own backend thread and queues are
    destroyed at the end of the program in an order the project does not control. A log call there would then use an
    object that no longer exists. This reports each call of PUBSUB_LOG, PUBSUB_LOG_STR or one of Quill's LOG_ macros
    written in the body of a destructor. A call of a function that itself logs is not found. Writing to standard output
    or standard error is allowed: the standard streams are never destroyed while the program runs.
    """
    stripped_text = ''.join(stripped)
    line_starts = []
    offset = 0
    for line in stripped:
        line_starts.append(offset)
        offset += len(line)

    violations = []
    for destructor in _DESTRUCTOR_BODY_RE.finditer(stripped_text):
        qualifier, name = destructor.group(1), destructor.group(2)
        if qualifier is not None and qualifier != name:
            continue
        depth = 1
        position = destructor.end()
        while depth > 0 and position < len(stripped_text):
            if stripped_text[position] == '{':
                depth += 1
            elif stripped_text[position] == '}':
                depth -= 1
            position += 1
        body_start = destructor.end()
        for call in _LOGGING_CALL_RE.finditer(stripped_text, body_start, position):
            line_number = bisect.bisect_right(line_starts, call.start())
            violations.append(Violation(path, line_number,
                                        f"logging in the destructor of '{name}'; the coding rules ban it, because the logger "
                                        "may already have been destroyed when a destructor runs"))
    return violations


# ── Check 33: configuration settings that may be left out ────────────────────
# Every setting a component reads must be in its file, so that anyone reading the file sees every value the component
# runs on; a setting that may be left out is invisible, because nothing in the file shows that it exists or what value
# is used instead. A loader reads a setting with get_required_except, which throws when it is missing. Three forms make
# a setting optional, and each is refused here:
#
#   - asking has_key whether the setting is there, and reading it only if it is;
#   - calling get_required and throwing its result away with static_cast<void>, so that a missing setting leaves the
#     value as it was;
#   - calling get_required, keeping whether the setting was found, and then reading it only when it was found
#     ("if (found) ..."), or, when it was not, doing something other than refusing ("if (!found) value = ...").
#
# A loader may still call get_required and keep its result, so long as a missing setting then stops it: the next test
# of the result must be of its being missing, followed by a throw, a refusal, a problem recorded, or a return of a
# failure ("return {false, ...}"). The test that a setting is missing may be shared with others, as in
# "if (!has_comp_id || !has_firm)".
#
# The table lists the places where a setting may still be left out, each with its reason. It is matched by the setting's
# name, or a fragment of it, on the line that reads it; an entry whose place has gone is reported, so that the table
# never permits what no longer exists.

_TEST_EVENTS = ('the test_events section, the one part of a configuration that is optional on purpose: a production file '
                'should never mention test hooks, so leaving the section out is the way to say they are off (BUG-0370)')
_REFUSED_SETTING = ('looked for only in order to refuse it: a file that sets it is stopped at start-up with a message '
                    'saying the setting no longer exists')
_GRACE_PERIOD_OF_ITS_OWN = ("a comp id's cancel-on-disconnect grace period, left out when the comp id has none of its own, which is the "
                            "usual case: the order gateway's [cancel_on_disconnect] grace_period then applies, and goes on applying "
                            "when an operator changes it (BUG-0370)")
_SHARE_OF_ITS_OWN = ("a firm's most new orders in a day, left out when the firm has no limit of its own, which is how a new firm "
                     "starts: the sequencer's [commands] default_firm_new_orders_in_a_day then applies, and goes on applying "
                     "when an operator changes it (BUG-0370)")
_CPU_LAYOUT_JAVA = 'in the CPU layout file, left out for the Java components, which have no Quill backend (BUG-0370)'

# Each entry: (path relative to the project root, a fragment of the line that is permitted, why).
_PERMITTED_OPTIONAL_SETTINGS = [
    ('libraries/pubsub_itc_fw/include/pubsub_itc_fw/TestEventsConfiguration.hpp', 'test_events.', _TEST_EVENTS),
    ('applications/authentication_service/AuthenticationServiceConfigurationLoader.cpp', 'admin.tls_require_client_certificate',
     _REFUSED_SETTING),
    ('applications/authentication_service/AuthenticationServiceConfigurationLoader.cpp', 'cancel_on_disconnect_grace_period',
     _GRACE_PERIOD_OF_ITS_OWN),
    ('applications/sequencer/FirmShares.cpp', 'share_key', _SHARE_OF_ITS_OWN),
    ('libraries/pubsub_itc_fw/src/CpuLayout.cpp', '.quill_backend_core', _CPU_LAYOUT_JAVA),
]

# Entries of _PERMITTED_OPTIONAL_SETTINGS that matched at least one line in this run.
_USED_PERMITTED_OPTIONAL_SETTINGS: set = set()

# has_key is declared and defined in TomlConfiguration itself; those are not uses.
_HAS_KEY_DEFINITIONS = ('libraries/pubsub_itc_fw/include/pubsub_itc_fw/TomlConfiguration.hpp',
                        'libraries/pubsub_itc_fw/src/TomlConfiguration.cpp')
_HAS_KEY_RE = re.compile(r'\bhas_key\s*\(')
_DISCARDED_GET_REQUIRED_RE = re.compile(r'static_cast\s*<\s*void\s*>\s*\(\s*[\w.]+\s*(?:\.|->)\s*get_required\s*\(')
_KEPT_GET_REQUIRED_RE = re.compile(r'\bauto\s*\[\s*(\w+)\s*,\s*\w+\s*\]\s*=\s*[\w.]+\s*(?:\.|->)\s*get_required\s*\(')
# What may follow "if (!found ...) {": the loader stops, refuses, or records the setting as a problem.
_REFUSAL_RE = re.compile(r'\bthrow\b|\brefuse\s*\(|\bproblems_\s*\.\s*push_back\s*\(|\breturn\s*\{\s*false\b')


def _missing_setting_is_refused(found: str, stripped: list[str], start: int) -> bool:
    """Whether the first test of @p found after line @p start is of its being missing, followed on the next line that
    is not blank by a refusal. Lines that do not mention @p found, such as a second read whose result is tested with
    this one, are passed over; the search stops after a few lines, as the test always follows the read closely."""
    mention = re.compile(r'\b' + re.escape(found) + r'\b')
    for i in range(start + 1, min(start + 6, len(stripped))):
        line = stripped[i]
        if not mention.search(line):
            continue
        if not re.search(r'\bif\s*\(.*!\s*' + re.escape(found) + r'\b', line):
            return False
        # A comment's words are blanked in the stripped text but its markers are kept, so a line that is only a comment
        # is passed over, as is a blank one.
        following = next((later for later in stripped[i + 1:] if later.strip() and not later.lstrip().startswith(('//', '/*', '*'))), '')
        return _REFUSAL_RE.search(line) is not None or _REFUSAL_RE.search(following) is not None
    return False


def check_optional_settings(path: Path, lines: list[str], stripped: list[str]) -> list[Violation]:
    """Flag a configuration setting that may be left out of its file, unless _PERMITTED_OPTIONAL_SETTINGS lists it."""
    relative = _relative_to_project(path)
    if not _is_venue_code(path) or relative in _HAS_KEY_DEFINITIONS:
        return []
    entries = [(fragment, why) for entry_path, fragment, why in _PERMITTED_OPTIONAL_SETTINGS if entry_path == relative]
    violations: list[Violation] = []
    for i, line in enumerate(stripped):
        problem = None
        if _HAS_KEY_RE.search(line):
            problem = 'has_key asks whether a setting is in the file, so that it can be left out'
        elif _DISCARDED_GET_REQUIRED_RE.search(line):
            problem = "the result of get_required is thrown away, so a missing setting leaves the value as it was"
        else:
            kept = _KEPT_GET_REQUIRED_RE.search(line)
            if kept and not _missing_setting_is_refused(kept.group(1), stripped, i):
                problem = (f"whether the setting was found ({kept.group(1)}) is used to read it only when present, or to "
                           "carry on without it, rather than to refuse the file")
        if problem is None:
            continue
        # The setting's name is in a string, which the stripped text has emptied, so the table is matched on the line
        # as written.
        permitted = next((fragment for fragment, _why in entries if fragment in lines[i]), None)
        if permitted is not None:
            _USED_PERMITTED_OPTIONAL_SETTINGS.add((relative, permitted))
            continue
        violations.append(Violation(path, i + 1,
            f"{problem}. Every setting a component reads must be in its file: read it with get_required_except, and add "
            "it to every file that leaves it out (BUG-0370). If it truly must be optional, list it with its reason in "
            "_PERMITTED_OPTIONAL_SETTINGS in scripts/check_standards.py"))
    return violations


_PROPERTY_WITH_DEFAULT_RE = re.compile(r'\bgetProperty\s*\(\s*"[^"]*"\s*,')


def check_java_property_defaults(path: Path, lines: list[str]) -> list[Violation]:
    """Flag a Java component reading a setting with a default, so that the file may leave it out. Tests are not checked."""
    if path.suffix != '.java' or '/src/main/' not in path.as_posix():
        return []
    return [Violation(path, i + 1,
                      "getProperty with a default lets the file leave the setting out, and nothing then shows what value is used. "
                      "Read it without a default, and refuse to start when it is missing (BUG-0384)")
            for i, line in enumerate(lines) if _PROPERTY_WITH_DEFAULT_RE.search(line)]


_TEMPORARY_DIRECTORY_RE = re.compile(r'\bTempDir\s*\(\s*\)')


def check_tests_use_a_scratch_directory(path: Path, _lines: list[str], stripped: list[str]) -> list[Violation]:
    """Flag GoogleTest's temporary directory, which is /tmp: every user of the machine shares it, so two runs of the tests
    at once could write over each other's files."""
    return [Violation(path, i + 1,
                      "TempDir() is /tmp, which the whole machine shares. Use make_scratch_directory() from "
                      "pubsub_itc_fw/tests_common/ScratchDirectory.hpp (BUG-0345)")
            for i, line in enumerate(stripped) if _TEMPORARY_DIRECTORY_RE.search(line)]


def report_unused_permitted_optional_settings() -> list[str]:
    """Entries of _PERMITTED_OPTIONAL_SETTINGS that matched nothing. Run only on the whole tree: an entry whose setting is
    now required must be deleted."""
    return [f"scripts/check_standards.py: _PERMITTED_OPTIONAL_SETTINGS lists '{fragment}' in {entry_path} ({why}), and "
            "nothing there makes a setting optional any more; delete the entry"
            for entry_path, fragment, why in _PERMITTED_OPTIONAL_SETTINGS
            if (entry_path, fragment) not in _USED_PERMITTED_OPTIONAL_SETTINGS]

_CHECKS = [
    check_copyright_and_licence,
    check_defines,
    check_screaming_snake_case,
    check_camel_case,
    check_null,
    check_std_size_t,
    check_using_namespace_std,
    check_noexcept,
    check_final,
    check_include_quotes,
    check_line_length,
    check_non_ascii,
    check_brace_comments,
    check_double_underscore,
    check_trailing_return_type,
    check_tabs,
    check_east_const,
    check_static_file_scope,
    check_s_prefix_static,
    check_doxygen_throws,
    check_pragma_once,
    check_template_on_own_line,
    check_banner_dividers,
    check_include_order,
    check_explicit_single_arg_ctor,
    check_destructor_before_constructors,
    check_bool_literal_argument,
    check_fixed_encode_buffer,
    check_printf_family,
    check_namespace_matches_directory,
    check_doxygen_blank_line,
    check_locks,
    check_raw_thread,
    check_shared_memory_uses,
    check_wal_reads,
    check_digit_separators,
    check_logging_in_destructor,
    check_optional_settings,
    check_tests_use_a_scratch_directory,
]


# ── File discovery ────────────────────────────────────────────────────────────

def find_python_files(root: Path) -> list[Path]:
    """The Python sources under scripts/, python/ and db/, but not the copies a package build or a virtual environment
    leaves there, which are not source: anything under a directory named __pycache__, build, .venv or venv."""
    not_source = {'__pycache__', 'build', '.venv', 'venv'}
    found = []
    for top in ('scripts', 'python', 'db'):
        if (root / top).is_dir():
            found.extend(path for path in (root / top).rglob('*.py') if not_source.isdisjoint(path.relative_to(root).parts))
    return sorted(found)


def find_java_files(root: Path) -> list[Path]:
    """The Java sources of each module under java/, main and test, but not the code generated into target/."""
    java_root = root / 'java'
    if not java_root.is_dir():
        return []
    return sorted(path for module in java_root.iterdir() if (module / 'src').is_dir() for path in (module / 'src').rglob('*.java'))


def find_cpp_files(root: Path) -> list[Path]:
    """Every .hpp and .cpp file under libraries/ and applications/ in @p root."""
    files = []
    for top in ('libraries', 'applications'):
        scan_root = root / top
        if not scan_root.is_dir():
            continue
        for path in sorted(scan_root.rglob('*')):
            if path.suffix in ('.hpp', '.cpp'):
                files.append(path)
    return files


# ── Entry point ───────────────────────────────────────────────────────────────

def main() -> int:
    """Checks the files named, or the whole tree, and prints each violation; returns 0 when there is none, otherwise 1,
    which is also the status when no file was found to check."""
    parser = argparse.ArgumentParser(
        description='Check C++ source files for coding-standard violations, and C++, Java and Python source files for the copyright and '
                    'licence lines.',
    )
    parser.add_argument(
        'paths', nargs='*', type=Path,
        help='Files or directories to check. '
             'Default: scan from the project root (directory of this script).',
    )
    parser.add_argument(
        '--root', type=Path, default=Path(__file__).resolve().parent.parent,
        help='Project root used when no explicit paths are given.',
    )
    args = parser.parse_args()

    java_files: list[Path] = []
    if args.paths:
        files: list[Path] = []
        for path in args.paths:
            if path.is_dir():
                files.extend(find_cpp_files(path))
            elif path.suffix in ('.hpp', '.cpp'):
                files.append(path)
            elif path.suffix in ('.java', '.py'):
                java_files.append(path)
            else:
                print(f"warning: skipping {path} (not a .hpp, .cpp, .java or .py file)",
                      file=sys.stderr)
    else:
        files = find_cpp_files(args.root)
        java_files = find_java_files(args.root) + find_python_files(args.root)

    if not files and not java_files:
        print("No C++, Java or Python files found.", file=sys.stderr)
        return 1

    # Collect project functions declaring a bool parameter from the whole tree,
    # not just the files being checked, so check 25 resolves callees correctly
    # even when a single file is passed on the command line.
    _PROJECT_BOOL_PARAM_FUNCTIONS.clear()
    _PROJECT_BOOL_PARAM_FUNCTIONS.update(_collect_bool_param_functions(find_cpp_files(args.root)))

    total = 0
    for path in files:
        try:
            text = path.read_text(encoding='utf-8', errors='replace')
        except OSError as exc:
            print(f"error: cannot read {path}: {exc}", file=sys.stderr)
            continue

        lines = text.splitlines(keepends=True)
        stripped_text = strip_comments_and_strings(text)
        stripped = stripped_text.splitlines(keepends=True)

        while len(stripped) < len(lines):
            stripped.append('\n')

        for check in _CHECKS:
            for violation in check(path, lines, stripped):
                print(violation)
                total += 1

    for message in report_whole_file_permitted_locks():
        print(message)
        total += 1

    # Java and Python are checked here for the copyright and licence lines, and Java for settings read with a default; Java's
    # other rules are java/checkstyle.xml's, and Python's are pylint's.
    for path in java_files:
        try:
            java_lines = path.read_text(encoding='utf-8', errors='replace').splitlines(keepends=True)
        except OSError as exc:
            print(f"error: cannot read {path}: {exc}", file=sys.stderr)
            continue
        for violation in check_copyright_and_licence(path, java_lines, java_lines) + check_java_property_defaults(path, java_lines):
            print(violation)
            total += 1

    if not args.paths:
        for message in (report_unused_permitted_locks() + report_unused_permitted_wal_reads()
                        + report_unused_permitted_optional_settings() + report_names_with_white_space(args.root)):
            print(message)
            total += 1

    if total > 0:
        print(f"\n{total} violation(s) found.")
        return 1

    print("No violations found.")
    return 0


if __name__ == '__main__':
    sys.exit(main())
