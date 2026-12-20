"""patch_pipedal's own tests.

Run with:  python3 patch_pipedal.py -lib-test [<pitar-src-dir> <pipedal-dir>]

Without arguments, only the library tests run (text manipulation, SourceFile, BlockExtractor,
version handling, try_patches). They need nothing but Python 3.12+.

With both directories, the real patches are also run against a throwaway copy of the PiPedal
files they touch (never the checkout itself): a dry run, a real run, a second run that must change
nothing, a run against a different PITAR_VERSION that must be refused, and the version warning.

A test marked @_known_bug documents a bug that hasn't been fixed yet. It is expected to fail and
is reported as KNOWN BUG without failing the run. When the bug is fixed, the test reports
"FIXED (remove @_known_bug)" so the marker can be taken off. Any other failure makes the run exit
with status 1.
"""

import contextlib
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Callable
from pathlib import Path
from typing import ClassVar

from . import lib, patches
from .common import (
    CodeNotFound,
    CountMismatch,
    IOFailure,
    PatchAbort,
    PatchMismatch,
    PatchNotNeeded,
    PatchSuccess,
    SourceType,
)
from .lib import (
    BlockExtractor,
    SourceFile,
    load_version_from_cpp,
    read_cmake_project_version,
    read_version_from_cpp,
    set_version,
    try_patches,
)
from .text_manip import (
    append_code,
    assert_contains_count,
    contains,
    extract_function_def,
    find_cpp_body_open,
    find_include_insert_pos,
    get_indent_for,
    indent_text,
    prepend_code,
    replace_code,
)

TEST_VERSION = '1.2.3'


# ================================================================================================
# A minimal test runner (pytest isn't installed on the Pi by default)
# ================================================================================================


class _Failure(Exception):
    pass


_TESTS: list[tuple[str, Callable[[], None], str | None]] = []


def _test(fn: Callable[[], None]) -> Callable[[], None]:
    _TESTS.append((fn.__name__, fn, None))
    return fn


def _known_bug(reason: str) -> Callable[[Callable[[], None]], Callable[[], None]]:
    def wrap(fn: Callable[[], None]) -> Callable[[], None]:
        _TESTS.append((fn.__name__, fn, reason))
        return fn

    return wrap


def _eq(what: str, got: object, expected: object) -> None:
    if got != expected:
        raise _Failure(f'{what}\n      expected: {expected!r}\n      got:      {got!r}')


def _true(what: str, cond: bool) -> None:
    if not cond:
        raise _Failure(what)


def _raises(what: str, exc_type: type[BaseException], fn: Callable[[], object]) -> BaseException:
    try:
        fn()
    except exc_type as e:
        return e
    except Exception as e:  # wrong exception type
        raise _Failure(f'{what}: expected {exc_type.__name__}, got {type(e).__name__}: {e}')
    raise _Failure(f'{what}: expected {exc_type.__name__}, nothing was raised')


# ================================================================================================
# Temporary source files
# ================================================================================================


class _TestSourceFile:
    """A temporary file opened as a SourceFile. Saved (when not a test run) on a clean exit,
    deleted afterwards either way."""

    SOURCE_TYPE: ClassVar[SourceType] = 'cpp'
    TEST_TEXT: ClassVar[str] = ''

    def __init__(self, text: str | None = None, is_test: bool = True, newline: str = '\n') -> None:
        self._file = tempfile.NamedTemporaryFile('w', delete=False, newline=newline, suffix='.txt')  # noqa: SIM115
        self._file.write(self.TEST_TEXT if text is None else text)
        self._file.close()
        self.path = Path(self._file.name)
        try:
            self._source_file = SourceFile(self._file.name, is_test, self.SOURCE_TYPE)
        except BaseException:
            os.remove(self._file.name)
            raise

    def read_back(self) -> str:
        return self.path.read_text(encoding='utf-8')

    def __enter__(self) -> SourceFile:
        return self._source_file

    def __exit__(self, exc_type, exc, tb) -> None:
        try:
            if exc_type is None:
                self._source_file.save()
        finally:
            os.remove(self._file.name)


class TestCPPSourceFile(_TestSourceFile):
    SOURCE_TYPE: ClassVar[SourceType] = 'cpp'
    TEST_TEXT: ClassVar[str] = """// Blah blah
// Abc123

using namespace std;

void test(int x, int y)
{
    int p = 0;
    int z = x + y;
    if (z < 3)
        p = 5;
    else if (z >= 3)
    {
        p++;
        if (z + p == 7)
        {
            p -= 2;
        }
    }
}

void asdf()
{
    // asdf
    float xyz = 4.0;
    auto xcv = [&x](int &foo)
    {
        foo = foo * 5;
        if (foo < 15)
            return 1;
        xyz = 35.0;
        return foo * 10;
    };
    if (1 + 2 == 3)
        test(1, 2);
    xyz = 35.0;
}"""


class TestCMakeSourceFile(_TestSourceFile):
    SOURCE_TYPE: ClassVar[SourceType] = 'cmake'
    TEST_TEXT: ClassVar[str] = """cmake_minimum_required(VERSION 3.16)

project(patch_test VERSION 1.0.0)

add_executable(patch_test
    foo.cpp foo.h
    bar.cpp bar.h
)

target_include_directories(patch_test PRIVATE
    $~/abc/123
)

target_link_libraries(patch_test PRIVATE pthread)
"""


def _use_test_version() -> None:
    set_version('PITAR_VERSION', TEST_VERSION)


# ================================================================================================
# Expected texts for the original tests (kept so their behaviour stays pinned)
# ================================================================================================

WITH_PATCH_VER = """// Blah blah
// Abc123

// PITAR_VERSION = "1.2.3"

using namespace std;

void test(int x, int y)
{
    int p = 0;
    int z = x + y;
    if (z < 3)
        p = 5;
    else if (z >= 3)
    {
        p++;
        if (z + p == 7)
        {
            p -= 2;
        }
    }
}

void asdf()
{
    // asdf
    float xyz = 4.0;
    auto xcv = [&x](int &foo)
    {
        foo = foo * 5;
        if (foo < 15)
            return 1;
        xyz = 35.0;
        return foo * 10;
    };
    if (1 + 2 == 3)
        test(1, 2);
    xyz = 35.0;
}"""

INJECT_INCLUDE = WITH_PATCH_VER.replace('using namespace std;', '#include "foo.h"\nusing namespace std;', 1)

XCV_EXTRACT = """auto xcv = [&x](int &foo)
    {
        foo = foo * 5;
        if (foo < 15)
            return 1;
        xyz = 35.0;
        return foo * 10;
    };"""

ASDF_EXTRACT = """void asdf()
{
    // asdf
    float xyz = 4.0;
    auto xcv = [&x](int &foo)
    {
        foo = foo * 5;
        if (foo < 15)
            return 1;
        xyz = 35.0;
        return foo * 10;
    };
    if (1 + 2 == 3)
        test(1, 2);
    xyz = 35.0;
}"""

ASDF_REPLACE = """void asdf()
{
    // asdf
    float xyz = 4.0;
    auto xcv = [&x](int &foo)
    {
        foo = foo * 5;
        if (foo < 15)
            return 1;
        double f = 9.0;
        f += xyz;
        return foo * 10;
    };
    if (1 + 2 == 3)
        test(1, 2);
    double f = 9.0;
    f += xyz;
}"""


# ================================================================================================
# Original tests
# ================================================================================================


@_test
def original_inject_version() -> None:
    _use_test_version()
    with TestCPPSourceFile() as file:
        _eq('PITAR_VERSION marker after the leading comments', file.get_text(), WITH_PATCH_VER)


@_test
def original_inject_include() -> None:
    _use_test_version()
    with TestCPPSourceFile() as file:
        file.prepend_code('using namespace std;', '#include "foo.h"')
        _eq('include prepended to the using line', file.get_text(), INJECT_INCLUDE)


@_test
def original_extract_lambda_with_endswith() -> None:
    _use_test_version()
    with TestCPPSourceFile() as file:
        with BlockExtractor(file, 'auto xcv = [&x](int &foo)', endswith=';') as xcv:
            _eq('lambda block including the trailing ;', xcv.get_text(), XCV_EXTRACT)


@_test
def original_extract_function_and_multi_replace() -> None:
    _use_test_version()
    with TestCPPSourceFile() as file:
        with BlockExtractor(file, 'void asdf()') as asdf:
            _eq('function block', asdf.get_text(), ASDF_EXTRACT)
            asdf.replace_code('xyz = 35.0;', 'double f = 9.0;\nf += xyz;', count=0)
            _eq('multi-line, multi-count replace with auto-indent', asdf.get_text(), ASDF_REPLACE)
        _true('commit put the block back into the file', ASDF_REPLACE in file.get_text())


# ================================================================================================
# text_manip
# ================================================================================================


@_test
def indent_text_rules() -> None:
    _eq('first line not indented', indent_text('a\nb\n\nc', 4, False), 'a\n    b\n\n    c')
    _eq('first line indented, empty lines left empty', indent_text('a\n\nb', 2, True), '  a\n\n  b')
    _eq('CRLF input is split too', indent_text('a\r\nb', 2, True), '  a\n  b')


@_test
def get_indent_for_first_and_last_line() -> None:
    text = 'x\n    first();\n        second();\n'
    m = re.search(r'first\(\);\n\s*second\(\);', text)
    assert m is not None
    _eq('indent of the first line of a match', get_indent_for(text, m, 'first', 0), 4)
    _eq('indent of the last line of a match', get_indent_for(text, m, 'last', 0), 8)
    _eq('adjustment applied', get_indent_for(text, m, 'first', 2), 6)
    _eq('never negative', get_indent_for(text, m, 'first', -10), 0)
    m0 = re.search('x', text)
    assert m0 is not None
    _eq('a match on the first line of the text', get_indent_for(text, m0, 'first', 0), 0)


@_test
def contains_and_counts() -> None:
    text = 'a(1); a(1); b(2);'
    _true('plain string search escapes regex characters', contains(text, 'a(1);'))
    _true('regex search', contains(text, r'b\(\d\)', 're'))
    _true('absent', not contains(text, 'c('))
    assert_contains_count(text, 'a(1);', count=2)
    _raises('wrong count', CountMismatch, lambda: assert_contains_count(text, 'a(1);', count=1))
    _raises('count=0 means "at least one"', CodeNotFound, lambda: assert_contains_count(text, 'zz', count=0))


@_test
def count_mismatch_messages() -> None:
    e = _raises('too few', CountMismatch, lambda: replace_code('x', 'y', 'z', count=2))
    _true('too few is reported as such', 'too few' in str(e))
    e = _raises('too many', CountMismatch, lambda: replace_code('y y', 'y', 'z', count=1))
    _true('too many is reported as such', 'too many' in str(e))


@_test
def count_mismatch_wording() -> None:
    e = _raises('too few', CountMismatch, lambda: replace_code('x', 'y', 'z', count=2))
    _true('message says "injection site"', 'injection site' in str(e))


@_test
def replace_counts() -> None:
    _eq('count=1 replaces exactly one', replace_code('a b', 'a', 'X'), 'X b')
    _eq('count=0 replaces all', replace_code('a a a', 'a', 'X', count=0), 'X X X')
    _eq('count=N replaces N when there are exactly N', replace_code('a a', 'a', 'X', count=2), 'X X')
    _raises('missing site', CodeNotFound, lambda: replace_code('a', 'b', 'X', count=0))


@_test
def replace_with_lambda_and_regex() -> None:
    got = replace_code('v1.2', r'v(\d+)\.(\d+)', lambda m: f'v{m.group(2)}.{m.group(1)}', find_mode='re')
    _eq('lambda replacement with groups', got, 'v2.1')


@_test
def replace_auto_indent() -> None:
    text = 'void f()\n{\n    old();\n}\n'
    got = replace_code(text, 'old();', 'new1();\nnew2();')
    _eq('continuation lines take the indent of the matched line', got, 'void f()\n{\n    new1();\n    new2();\n}\n')
    got = replace_code(text, 'old();', 'new1();\nnew2();', auto_indent=False)
    _eq('no auto-indent', got, 'void f()\n{\n    new1();\nnew2();\n}\n')


@_test
def prepend_to_line_start() -> None:
    text = 'void f()\n{\n    target();\n}\n'
    _eq(
        'prepended block goes on its own line(s) before the target line, indented like it',
        prepend_code(text, 'target();', 'a();\nb();'),
        'void f()\n{\n    a();\n    b();\n    target();\n}\n',
    )
    _eq(
        'indent adjustment',
        prepend_code(text, 'target();', 'a();', indent=4),
        'void f()\n{\n        a();\n    target();\n}\n',
    )


@_test
def prepend_mid_line_target_is_not_found_at_line_start() -> None:
    # to_line_start requires the target to start its line (after indentation)
    text = 'x = 1; target();\n'
    _raises('target in the middle of a line', CodeNotFound, lambda: prepend_code(text, 'target();', 'a();', count=0))
    _eq(
        'to_line_start=False allows it',
        prepend_code(text, 'target();', 'a(); ', spacer='', to_line_start=False, auto_indent=False),
        'x = 1; a(); target();\n',
    )


@_test
def prepend_auto_indent_needs_newline_spacer() -> None:
    _raises('auto-indent with a non-newline spacer', ValueError, lambda: prepend_code('a\n', 'a', 'b', spacer=' '))


@_test
def append_to_line_end() -> None:
    text = '{\n    call(x); // comment\n    next();\n}\n'
    _eq(
        'appended after the rest of the matched line, indented like it',
        append_code(text, 'call(x);', 'added();'),
        '{\n    call(x); // comment\n    added();\n    next();\n}\n',
    )


@_test
def append_multiline_match_uses_last_line_indent() -> None:
    text = '{\n    for (;;)\n    {\n        loop();\n    }\n}\n'
    got = append_code(text, re.escape('loop();') + r'\s*}', 'after();', find_mode='re')
    _eq('indent of the last matched line', got, '{\n    for (;;)\n    {\n        loop();\n    }\n    after();\n}\n')


# ================================================================================================
# extract_function_def
# ================================================================================================


@_test
def extract_skips_braces_in_comments_and_literals() -> None:
    text = (
        'void f()\n{\n'
        '    // } in a comment\n'
        '    /* { in a block comment */\n'
        '    const char *s = "} in a string \\" {";\n'
        "    char c = '}';\n"
        '    const char *r = R"x(} raw { )x";\n'
        '    if (c) { g(); }\n'
        '}\nvoid h() {}\n'
    )
    block, start, stop = extract_function_def('cpp', text, 'void f()')
    _true('block stops before h()', 'void h()' not in block)
    _eq('positions match the text', text[start:stop], block)
    _true('block ends with }', block.endswith('}'))


@_test
def extract_cmake_brackets_and_comments() -> None:
    text = 'project(x\n  # ) in a comment\n  "a ) string"\n  [==[ ) bracket ]==]\n  VERSION 1.2.3)\nother()\n'
    block, _, _ = extract_function_def('cmake', text, 'project(', braces='()', fn_header_ends_with_opening_brace=True)
    _true('whole project() call extracted', block.endswith('VERSION 1.2.3)'))


@_test
def extract_start_offset_and_iteration() -> None:
    text = 'void Stop() { a(); }\nvoid Stop() { b(); }\n'
    b1, _, stop1 = extract_function_def('cpp', text, 'void Stop()')
    b2, _, _ = extract_function_def('cpp', text, 'void Stop()', start=stop1)
    _true('first block', 'a();' in b1)
    _true('second block found from the first block end', 'b();' in b2)


@_test
def extract_errors() -> None:
    _raises('header missing', PatchAbort, lambda: extract_function_def('cpp', 'int x;', 'void f()'))
    _raises('no closing brace', PatchAbort, lambda: extract_function_def('cpp', 'void f() { {', 'void f()'))
    _raises('wrong first brace', PatchAbort, lambda: extract_function_def('cpp', 'void f() } {', 'void f()'))
    _raises(
        'endswith not found', PatchAbort, lambda: extract_function_def('cpp', 'void f() {}', 'void f()', endswith=';')
    )
    _raises('bad braces argument', ValueError, lambda: extract_function_def('cpp', 'x', 'x', braces='{'))


@_test
def extract_header_in_comment() -> None:
    text = '// see void f() below\nint x;\nvoid f()\n{\n    body();\n}\n'
    block, _, _ = extract_function_def('cpp', text, 'void f()')
    _true('block starts at the real definition, not in the comment', block.startswith('void f()\n{'))


@_test
def extract_digit_separator() -> None:
    text = "void f()\n{\n    int x = 1'000; char c = '{';\n    g();\n}\nvoid h() {}\n"
    block, _, _ = extract_function_def('cpp', text, 'void f()')
    _true('block is exactly f()', block.endswith('g();\n}'))


@_test
def extract_ctor_initializer_braces() -> None:
    text = 'Foo::Foo(int bar) : y(std::chrono::milliseconds{bar}) {\n    go();\n}\nint after;\n'
    block, _, _ = extract_function_def('cpp', text, 'Foo::Foo(')
    _eq(
        'brace inside a parenthesized initializer',
        block,
        'Foo::Foo(int bar) : y(std::chrono::milliseconds{bar}) {\n    go();\n}',
    )
    text = 'Foo::Foo(int bar)\n    : y{bar}, z{std::array<int, 2>{1, 2}}\n{\n    go();\n}\n'
    block, _, _ = extract_function_def('cpp', text, 'Foo::Foo(')
    _eq('brace-initializers, one nested', block, text.rstrip('\n'))
    block, _, _ = extract_function_def('cpp', 'Foo::Foo() : a{1} { go(); }\nint after;\n', 'Foo::Foo(')
    _eq('brace-initializer right before a one-line body', block, 'Foo::Foo() : a{1} { go(); }')
    block, _, _ = extract_function_def('cpp', 'Foo::Foo() : Base<int>{3}, b("{") {}\n', 'Foo::Foo(')
    _eq('template base and a brace in a string', block, 'Foo::Foo() : Base<int>{3}, b("{") {}')


@_test
def extract_braces_in_parameters_and_qualifiers() -> None:
    text = 'void f(Opts o = Opts{}, int x = {})\n{\n    go();\n}\n'
    block, _, _ = extract_function_def('cpp', text, 'void f(')
    _eq('braces in default arguments', block, text.rstrip('\n'))
    text = 'auto f() noexcept(noexcept(T{})) -> std::vector<int>\n{\n    return {};\n}\n'
    block, _, _ = extract_function_def('cpp', text, 'auto f(')
    _eq('noexcept(...) with a brace, trailing return type', block, text.rstrip('\n'))
    text = "void c(char x = '{', int y = [] { return 1; }())\n{\n    go();\n}\n"
    block, _, _ = extract_function_def('cpp', text, 'void c(')
    _eq('char literal and lambda in default arguments', block, text.rstrip('\n'))
    text = 'class Foo : public Base\n{\n    int x;\n};\n'
    block, _, _ = extract_function_def('cpp', text, 'class Foo', endswith=';')
    _eq("a base-class colon isn't an initializer list", block, text.rstrip('\n'))


@_test
def extract_skips_matches_without_a_body() -> None:
    text = 'void g(int);\nvoid g(int x)\n{\n    go();\n}\n'
    block, start, _ = extract_function_def('cpp', text, 'void g(')
    _eq('declaration skipped, definition found', block, 'void g(int x)\n{\n    go();\n}')
    _eq('start position is the definition', start, text.index('void g(int x)'))
    text = (
        'int main()\n{\n    if (Foo::bar(1)) { x(); }\n    Foo::bar(2);\n}\nint Foo::bar(int n)\n{\n    return n;\n}\n'
    )
    block, _, _ = extract_function_def('cpp', text, 'Foo::bar(')
    _eq('calls in a condition and a statement skipped', block, 'Foo::bar(int n)\n{\n    return n;\n}')
    _raises(
        'only "= default;"', CodeNotFound, lambda: extract_function_def('cpp', 'Foo::Foo() = default;\n', 'Foo::Foo(')
    )
    e = _raises('only a declaration', CodeNotFound, lambda: extract_function_def('cpp', 'void g(int);\n', 'void g('))
    _true('message says a body was wanted', 'with a body' in str(e))


@_test
def find_cpp_body_open_positions() -> None:
    text = 'Foo::Foo() : a{1}, b(2) {}'
    _eq('body brace after the initializers', find_cpp_body_open(text, 0), text.rindex('{'))
    _raises('";" first', CodeNotFound, lambda: find_cpp_body_open('void f();', 0))
    _raises('unmatched ")" first', CodeNotFound, lambda: find_cpp_body_open('f(g(1)) { }', 2))
    _raises('unmatched "}" first', CodeNotFound, lambda: find_cpp_body_open('g(1) } void h() {}', 0))
    _raises('no brace at all', CodeNotFound, lambda: find_cpp_body_open('void f()', 0))
    _eq('comments are ignored', find_cpp_body_open('void f() /* { */ // {\n{}', 0), 22)


# ================================================================================================
# SourceFile
# ================================================================================================


@_test
def sourcefile_marker_after_leading_comments() -> None:
    _use_test_version()
    with TestCPPSourceFile('/* licence\n * text */\n// more\n#include <x>\n') as f:
        _eq(
            'marker after a block comment and a line comment',
            f.get_text(),
            '/* licence\n * text */\n// more\n\n// PITAR_VERSION = "1.2.3"\n#include <x>\n',
        )
    with TestCPPSourceFile('#include <x>\n') as f:
        _eq('no leading comment: marker first', f.get_text(), '// PITAR_VERSION = "1.2.3"\n#include <x>\n')


@_test
def sourcefile_cmake_marker() -> None:
    _use_test_version()
    with TestCMakeSourceFile() as f:
        _true(
            'CMake marker on the first line',
            f.get_text().startswith('# PITAR_VERSION = "1.2.3"\ncmake_minimum_required'),
        )


@_test
def sourcefile_cmake_append_keeps_list_indentation() -> None:
    _use_test_version()
    with TestCMakeSourceFile() as f:
        f.append_code(
            re.escape('add_executable(patch_test') + r'\s*$',
            '    baz.cpp baz.h',
            find_mode='re',
            re_flags=re.MULTILINE,
        )
        _true(
            'new list entry indented like the others',
            'add_executable(patch_test\n    baz.cpp baz.h\n    foo.cpp foo.h' in f.get_text(),
        )
        f.prepend_code('target_link_libraries(patch_test', 'message(STATUS "hi")\n')
        _true('blank line kept, not indented', 'message(STATUS "hi")\n\ntarget_link_libraries' in f.get_text())


@_test
def sourcefile_already_patched_and_mismatch() -> None:
    _use_test_version()
    _raises('same version', PatchNotNeeded, lambda: TestCPPSourceFile('// PITAR_VERSION = "1.2.3"\nint x;\n'))
    _raises('other version', PatchMismatch, lambda: TestCPPSourceFile('// PITAR_VERSION = "1.2.2"\nint x;\n'))
    # a marker that isn't on its own line is not a marker
    with TestCPPSourceFile('int x; // PITAR_VERSION = "1.2.2"\n') as f:
        _true('trailing comment ignored', f.get_text().count('PITAR_VERSION') == 2)


@_test
def sourcefile_other_version_variable_is_not_a_marker() -> None:
    _use_test_version()
    with TestCPPSourceFile('// PATCH_VER = "9.9.9"\nint x;\n') as f:
        _true("another tool's marker is ignored", '// PITAR_VERSION = "1.2.3"' in f.get_text())


@_test
def sourcefile_save_and_dry_run() -> None:
    _use_test_version()
    t2 = TestCPPSourceFile('int x;\n', is_test=False)
    with t2 as f:
        f.replace_code('int x;', 'int y;')
        f.save()
        _true(
            'saved file has the change and the marker',
            'int y;' in t2.read_back() and 'PITAR_VERSION' in t2.read_back(),
        )
    t3 = TestCPPSourceFile('int x;\n', is_test=True)
    with t3 as f:
        f.replace_code('int x;', 'int y;')
        f.save()
        _eq('dry run never writes', t3.read_back(), 'int x;\n')


@_test
def sourcefile_no_save_on_exception() -> None:
    _use_test_version()
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / 'f.cpp'
        path.write_text('int x;\n')
        try:
            with SourceFile(path, False, 'cpp') as f:
                f.replace_code('int x;', 'int y;')
                raise RuntimeError('boom')
        except RuntimeError:
            pass
        _eq('file untouched when the patch body raised', path.read_text(), 'int x;\n')
        with SourceFile(path, False, 'cpp') as f:
            f.replace_code('int x;', 'int y;')
        _true('saved on a clean exit', 'int y;' in path.read_text())


@_test
def sourcefile_crlf_normalised() -> None:
    _use_test_version()
    t = TestCPPSourceFile('int x;\r\nint y;\r\n', is_test=False, newline='')
    with t as f:
        _true('CRLF read as LF', '\r' not in f.get_text())
        f.save()
        _true('written back with LF line endings', '\r\n' not in t.path.read_bytes().decode())


@_test
def sourcefile_missing_file() -> None:
    _use_test_version()
    _raises('missing file', IOFailure, lambda: SourceFile('/nonexistent/dir/file.cpp', True, 'cpp'))


@_test
def sourcefile_bad_source_type() -> None:
    _use_test_version()
    _raises('unknown source type', ValueError, lambda: TestSourceTypeBogus())


class TestSourceTypeBogus(_TestSourceFile):
    SOURCE_TYPE: ClassVar[SourceType] = 'python'  # type: ignore[assignment]
    TEST_TEXT: ClassVar[str] = 'x = 1\n'


# ================================================================================================
# SourceFile.add_include
# ================================================================================================


def _include_after(text: str) -> str:
    """text with "#include <new>" inserted where add_include would put it"""
    pos, indent = find_include_insert_pos(text)
    return f'{text[:pos]}\n{indent}#include <new>{text[pos:]}'


@_test
def include_after_last_include() -> None:
    _eq(
        'after the last #include of the block',
        _include_after('// licence\n#include <a>\n#include "b.h"\n\nint x;\n'),
        '// licence\n#include <a>\n#include "b.h"\n#include <new>\n\nint x;\n',
    )
    _eq('no trailing newline', _include_after('#include <a>'), '#include <a>\n#include <new>')
    _eq(
        '#pragma once first',
        _include_after('#pragma once\n#include <a>\n'),
        '#pragma once\n#include <a>\n#include <new>\n',
    )


@_test
def include_skips_conditional_sections() -> None:
    _eq(
        'before an #ifdef/#else section',
        _include_after('#include <a>\n#ifdef X\n#include <x>\n#else\n#include <y>\n#endif\nint z;\n'),
        '#include <a>\n#include <new>\n#ifdef X\n#include <x>\n#else\n#include <y>\n#endif\nint z;\n',
    )
    _eq(
        '#if 0 with a nested #if',
        _include_after('#include <a>\n#if 0\n#include <dead>\n#if Y\n#endif\n#endif\n#include <b>\n'),
        '#include <a>\n#if 0\n#include <dead>\n#if Y\n#endif\n#endif\n#include <b>\n#include <new>\n',
    )
    _eq(
        'a #if continued onto a second line',
        _include_after('#include <a>\n#if defined(A) && \\\n    defined(B)\n#include <ab>\n#endif\n'),
        '#include <a>\n#include <new>\n#if defined(A) && \\\n    defined(B)\n#include <ab>\n#endif\n',
    )
    _raises(
        'nothing outside a conditional',
        CodeNotFound,
        lambda: find_include_insert_pos('#ifdef X\n#include <x>\n#endif\n'),
    )


@_test
def include_guards() -> None:
    guarded = '#ifndef FOO_H\n#define FOO_H\n#include <a>\n#if DEBUG\n#include <d>\n#endif\n#include <b>\nint x;\n#endif // FOO_H\n'
    _eq(
        'an include guard is not a conditional section',
        _include_after(guarded),
        guarded.replace('#include <b>\n', '#include <b>\n#include <new>\n'),
    )
    _eq(
        'nor after a #pragma once',
        _include_after('#pragma once\n' + guarded),
        '#pragma once\n' + guarded.replace('#include <b>\n', '#include <b>\n#include <new>\n'),
    )
    not_guard = '#ifndef X\n#define X 1\n#include <only_inside>\n#endif\n#include <outside>\n'
    _eq(
        "an #ifndef that doesn't wrap the file is a conditional",
        _include_after(not_guard),
        not_guard + '#include <new>\n',
    )


@_test
def include_ignores_comments_literals_and_braces() -> None:
    _eq(
        'block comment starting on the #include line',
        _include_after('#include <a> /* note\n   more */\nint x;\n'),
        '#include <a> /* note\n   more */\n#include <new>\nint x;\n',
    )
    text = (
        '#include <real>\n/*\n#include <fake1>\n*/\n// #include <fake2>\nconst char* s = R"(\n#include <fake3>\n)";\n'
    )
    _eq(
        'commented-out and raw-string #includes',
        _include_after(text),
        text.replace('<real>\n', '<real>\n#include <new>\n', 1),
    )
    text = '#include <real>\nextern "C" {\n#include <c_hdr.h>\n}\n#include <after_c>\n'
    _eq('inside extern "C" is skipped, after it still counts', _include_after(text), text + '#include <new>\n')
    _eq(
        '#define with a brace',
        _include_after('#define BEGIN {\n#include <a>\n'),
        '#define BEGIN {\n#include <a>\n#include <new>\n',
    )


@_test
def include_before_code() -> None:
    text = '#include <a>\n#include <b>\n\nvoid f()\n{\n    use_new();\n}\n\n#include <late>\n'
    _eq(
        'an #include after code is ignored',
        _include_after(text),
        text.replace('#include <b>\n', '#include <b>\n#include <new>\n', 1),
    )
    _eq(
        'indentation of the #include is kept',
        _include_after('  #include <ind>\n'),
        '  #include <ind>\n  #include <new>\n',
    )
    _raises(
        'code before every #include', CodeNotFound, lambda: find_include_insert_pos('namespace n {\n}\n#include <a>\n')
    )


@_test
def sourcefile_add_include() -> None:
    _use_test_version()
    with TestCPPSourceFile('#include <a>\n\nint x;\n') as f:
        f.add_include('#include "one.h"\n#include "two.h"')
        _eq(
            'multi-line code, after the marker and #include',
            f.get_text(),
            '// PITAR_VERSION = "1.2.3"\n#include <a>\n#include "one.h"\n#include "two.h"\n\nint x;\n',
        )
    with TestCPPSourceFile('#include <a>\nvoid f()\n{\n}\n') as f:
        with BlockExtractor(f, 'void f()'):
            _raises('refused while a block is open', RuntimeError, lambda: f.add_include('#include "x.h"'))
    with TestCMakeSourceFile() as f:
        _raises('C++ files only', ValueError, lambda: f.add_include('#include "x.h"'))


# ================================================================================================
# BlockExtractor
# ================================================================================================

NEST_SRC = """// header
void outer()
{
    int a = 1;
    void inner()
    {
        int b = 2;
    }
    int c = 3;
}
void other()
{
    int target = 0;
}
"""


@_test
def block_commit_only_on_success() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        try:
            with BlockExtractor(f, 'void outer()') as o:
                o.replace_code('int a = 1;', 'int a = 11;')
                raise RuntimeError('boom')
        except RuntimeError:
            pass
        _true('edit discarded', 'int a = 1;' in f.get_text())


@_test
def block_edits_limited_to_block() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        with BlockExtractor(f, 'void other()') as b:
            _raises('site outside the block', CodeNotFound, lambda: b.replace_code('int a = 1;', 'x', count=0))
            b.replace_code('int target = 0;', 'int target = 1;')
        _true('edit inside the block landed', 'int target = 1;' in f.get_text())


@_test
def block_next_pos_iterates_after_edits() -> None:
    _use_test_version()
    src = NEST_SRC + NEST_SRC.replace('outer', 'outer2').replace('other', 'other2')
    with TestCPPSourceFile(src) as f:
        names, start = [], 0
        for _ in range(4):
            with BlockExtractor(f, 'void ', start=start) as b:
                names.append(b.get_text().split('(')[0])
                b.replace_code('{', '{ /* edited */', count=0)
                start = b.get_source_next_pos()
        _eq(
            'each top-level block visited once, in order',
            names,
            ['void outer', 'void other', 'void outer2', 'void other2'],
        )


@_test
def block_nested_edits_reach_file() -> None:
    _use_test_version()
    t = TestCPPSourceFile(NEST_SRC, is_test=False)
    with t as f:
        with BlockExtractor(f, 'void outer()') as o:
            with BlockExtractor(o, 'void inner()') as i:
                i.replace_code('int b = 2;', 'int b = 22;')
            _true('outer sees the inner edit after the inner closes', 'int b = 22;' in o.get_text())
            o.replace_code('int c = 3;', 'int c = 33;')
        f.save()
        text = t.read_back()
        _true('both edits in the saved file', 'int b = 22;' in text and 'int c = 33;' in text)
        _true('nothing outside outer() changed', 'void other()\n{\n    int target = 0;\n}' in text)


@_test
def block_nested_cannot_reach_outside() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        with BlockExtractor(f, 'void outer()') as o:
            _raises('header outside the outer block', PatchAbort, lambda: BlockExtractor(o, 'void other()'))


@_test
def block_nested_offsets() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        with BlockExtractor(f, 'void outer()') as o:
            i = BlockExtractor(o, 'void inner()')
            inner_text = i.get_text()
            _eq(
                'inner positions are relative to the outer block',
                o.get_text()[i._block_start : i._block_stop],
                inner_text,
            )
            pos_in_file = f.get_text().find('void outer()') + i._block_start
            _eq('and map back to the file', f.get_text()[pos_in_file : pos_in_file + len(inner_text)], inner_text)


@_test
def block_nested_next_pos() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        with BlockExtractor(f, 'void outer()') as o:
            stop0 = o.get_source_next_pos()
            with BlockExtractor(o, 'void inner()') as i:
                i.replace_code('int b = 2;', 'int b = 22;')  # +1 char
            _eq('next pos moved by the nested edit', o.get_source_next_pos(), stop0 + 1)


@_test
def block_nested_stale_outer_edit() -> None:
    # Fixed by the open-child guard: editing an outer extractor while a nested one is open is
    # refused (RuntimeError) instead of being silently lost.
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        try:
            with BlockExtractor(f, 'void outer()') as o:
                with BlockExtractor(o, 'void inner()') as i:
                    o.replace_code('int a = 1;', 'int a = 11;')
                    i.replace_code('int b = 2;', 'int b = 22;')
        except (PatchAbort, RuntimeError):
            _true('refused edit left the file alone', 'int a = 1;' in f.get_text() and 'int b = 2;' in f.get_text())
            return  # refusing the interleaving is an acceptable fix
        text = f.get_text()
        _true('both edits kept', 'int a = 11;' in text and 'int b = 22;' in text)


@_test
def block_open_child_guard() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        before = f.get_text()
        with BlockExtractor(f, 'void outer()') as o:
            _raises('file edit while a block is open', RuntimeError, lambda: f.replace_code('int target = 0;', 'x'))
            _raises('file prepend while a block is open', RuntimeError, lambda: f.prepend_code('// header', 'y'))
            _raises('file append while a block is open', RuntimeError, lambda: f.append_code('// header', 'y'))
            _eq('refused edits changed nothing', f.get_text(), before)
            o.replace_code('int a = 1;', 'int a = 11;')
        _eq('only the block edit landed', f.get_text(), before.replace('int a = 1;', 'int a = 11;'))
        f.replace_code('int target = 0;', 'int target = 5;')
        _true('file edits work again once the block is closed', 'int target = 5;' in f.get_text())


@_test
def block_open_child_guard_after_exception() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        try:
            with BlockExtractor(f, 'void outer()'):
                raise ValueError('boom')
        except ValueError:
            pass
        f.replace_code('int target = 0;', 'int target = 5;')  # must not raise: the child count went back to 0
        _true('edit after a failed block', 'int target = 5;' in f.get_text())


ITER_SRC = """void Stop()
{
    one();
}
class B
{
    void Stop()
    {
        two();
        serviceThread->join();
    }
};
void Stop()
{
    three();
}
"""


@_test
def block_iter_extractors() -> None:
    _use_test_version()
    with TestCPPSourceFile(ITER_SRC) as f:
        seen = []
        for extractor in f.iter_block_extractors('void Stop()'):
            with extractor as b:
                seen.append(b.get_text().split('\n')[2].strip())
                if 'serviceThread->join();' in b.get_text():
                    b.prepend_code('serviceThread->join();', 'before();')
                    b.append_code('serviceThread->join();', 'after();')
        _eq('every Stop() visited once, in order', seen, ['one();', 'two();', 'three();'])
        text = f.get_text()
        _true('only the second Stop() patched', text.count('before();') == 1 and text.count('after();') == 1)
        _true('edits are inside that block', text.index('before();') < text.index('three();'))


@_test
def block_iter_extractors_start() -> None:
    _use_test_version()
    with TestCPPSourceFile(ITER_SRC) as f:
        start = f.get_text().index('class B')
        first = next(iter(f.iter_block_extractors('void Stop()', start=start)))
        _true('iteration starts at the start argument', 'two();' in first.get_text())


@_test
def sourcefile_marker_after_several_comment_blocks() -> None:
    _use_test_version()
    with TestCPPSourceFile('/* licence */\n\n// note\n\n#include <x>\n') as f:
        _eq(
            'marker right after the last comment, blank line before the code kept',
            f.get_text(),
            '/* licence */\n\n// note\n\n// PITAR_VERSION = "1.2.3"\n\n#include <x>\n',
        )


@_test
def block_nested_dry_run_and_marker() -> None:
    _use_test_version()
    t = TestCPPSourceFile(NEST_SRC, is_test=True)
    with t as f:
        with BlockExtractor(f, 'void outer()') as o:
            with BlockExtractor(o, 'void inner()') as i:
                i.replace_code('int b = 2;', 'int b = 22;')
        f.save()
        _eq('dry run wrote nothing', t.read_back(), NEST_SRC)
        _true('marker in memory', '// PITAR_VERSION = "1.2.3"' in f.get_text())


# ================================================================================================
# BlockExtractor.add_to_start / add_to_end
# ================================================================================================


def _added(text: str, header: str, start: str | None = '// S', end: str | None = '// E', **kwargs) -> str:
    """text after add_to_start(start) and add_to_end(end) on the block with the given header"""
    _use_test_version()
    with TestCPPSourceFile(text) as f:
        with BlockExtractor(f, header, **kwargs) as b:
            if start is not None:
                b.add_to_start(start)
            if end is not None:
                b.add_to_end(end)
        return f.get_text().removeprefix('// PITAR_VERSION = "1.2.3"\n')


@_test
def block_add_nested_namespaces() -> None:
    text = (
        'namespace pitar\n{\n    namespace epd\n    {\n        static void worker_fn()\n        {\n'
        '            int x = 1;\n        }\n    }\n}\n'
    )
    _eq(
        'indented like the block, closing brace keeps its indentation',
        _added(text, 'static void worker_fn()'),
        text.replace(
            '            int x = 1;\n        }',
            '            // S\n            int x = 1;\n            // E\n        }',
        ),
    )


@_test
def block_add_header_shapes() -> None:
    _eq(
        'const noexcept between the header and the brace',
        _added('void Foo::bar() const noexcept {\n    go();\n}\n', 'void Foo::bar()'),
        'void Foo::bar() const noexcept {\n    // S\n    go();\n    // E\n}\n',
    )
    _eq(
        'constructor with brace-initializers',
        _added('Foo::Foo(int bar)\n    : y{bar}, z(std::chrono::milliseconds{bar})\n{\n    go();\n}\n', 'Foo::Foo('),
        'Foo::Foo(int bar)\n    : y{bar}, z(std::chrono::milliseconds{bar})\n{\n    // S\n    go();\n    // E\n}\n',
    )
    _eq(
        "header_mode='re'",
        _added('int add(int a, int b)\n{\n    return a + b;\n}\n', r'int add\(int \w+, int \w+\)', header_mode='re'),
        'int add(int a, int b)\n{\n    // S\n    return a + b;\n    // E\n}\n',
    )
    _eq(
        "endswith=';'",
        _added('struct S\n{\n    int x;\n};\n', 'struct S', endswith=';'),
        'struct S\n{\n    // S\n    int x;\n    // E\n};\n',
    )
    _eq(
        'a brace in a comment before the body',
        _added('void g() // {\n{\n    a();\n}\n', 'void g()'),
        'void g() // {\n{\n    // S\n    a();\n    // E\n}\n',
    )


@_test
def block_add_indented_header_line_brace() -> None:
    text = 'class C\n{\n    void f() {\n        go();\n    }\n};\n'
    _eq(
        "an indented block's first line takes its indentation from the source",
        _added(text, 'void f()'),
        'class C\n{\n    void f() {\n        // S\n        go();\n        // E\n    }\n};\n',
    )


@_test
def block_add_one_line_bodies() -> None:
    _eq(
        'one-line body split onto its own lines',
        _added('int f() { return 1; }\n', 'int f()'),
        'int f() {\n    // S\n    return 1;\n    // E\n}\n',
    )
    _eq('empty body', _added('void f() {}\n', 'void f()'), 'void f() {\n    // S\n    // E\n}\n')
    _eq(
        'only add_to_end on a one-line body',
        _added('    int f() { return 1; }\n', 'int f()', start=None),
        '    int f() { return 1;\n        // E\n    }\n',
    )


@_test
def block_add_after_header_edit() -> None:
    _use_test_version()
    with TestCPPSourceFile('void PiPedalModel::RequestShutdown(bool restart)\n{\n    go();\n}\n') as f:
        with BlockExtractor(f, 'void PiPedalModel::RequestShutdown(bool restart)') as b:
            b.replace_code('void PiPedalModel::', 'bool PiPedalModel::')
            b.add_to_end('return true;')
            b.add_to_start('// S')
        _eq(
            'braces still found after the return type was replaced',
            f.get_text(),
            '// PITAR_VERSION = "1.2.3"\nbool PiPedalModel::RequestShutdown(bool restart)\n{\n    // S\n    go();\n'
            '    return true;\n}\n',
        )


@_test
def block_add_options() -> None:
    text = 'void f()\n{\n    go();\n}\n'
    _eq(
        'multi-line code; blank lines stay empty',
        _added(text, 'void f()', start='a();\n\nb();', end=None),
        'void f()\n{\n    a();\n\n    b();\n    go();\n}\n',
    )
    _use_test_version()
    with TestCPPSourceFile(text) as f:
        with BlockExtractor(f, 'void f()') as b:
            b.add_to_start('a();')
            b.add_to_start('b();')
            b.add_to_end('y();', indent=8)
            b.add_to_end('z();', auto_indent=False)
        _eq(
            'stacking order, indent and auto_indent=False',
            f.get_text().removeprefix('// PITAR_VERSION = "1.2.3"\n'),
            'void f()\n{\n    b();\n    a();\n    go();\n        y();\nz();\n}\n',
        )


@_test
def block_add_keeps_next_pos() -> None:
    _use_test_version()
    with TestCPPSourceFile('void Stop()\n{\n    one();\n}\nvoid Stop()\n{\n    two();\n}\n') as f:
        seen = []
        for extractor in f.iter_block_extractors('void Stop()'):
            with extractor as b:
                b.add_to_start('// added at the start')
                b.add_to_end('// added at the end')
                seen.append(b.get_text())
        _eq('each block visited once', len(seen), 2)
        _eq('both patched', f.get_text().count('// added at the start'), 2)
        _true('second block is two()', 'two();' in seen[1])


@_test
def block_add_nested_extractor() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        with BlockExtractor(f, 'void outer()') as o:
            with BlockExtractor(o, 'void inner()') as i:
                i.add_to_start('// in inner')
            o.add_to_end('// end of outer')
        text = f.get_text()
        _true('inner edit reached the file', '    {\n        // in inner\n        int b = 2;' in text)
        _true('outer edit after inner', '    int c = 3;\n    // end of outer\n}\nvoid other()' in text)


@_test
def block_add_cmake_parentheses() -> None:
    _use_test_version()
    with TestCMakeSourceFile('project(pitar\n    VERSION 1.0\n)\n') as f:
        with BlockExtractor(f, 'project(', braces='()', fn_header_ends_with_opening_brace=True) as b:
            b.add_to_start('DESCRIPTION "x"')
            b.add_to_end('LANGUAGES CXX')
        _eq(
            'text after the "(" moves onto its own line',
            f.get_text(),
            '# PITAR_VERSION = "1.2.3"\nproject(\n    DESCRIPTION "x"\n    pitar\n    VERSION 1.0\n    LANGUAGES CXX\n)\n',
        )
    with TestCMakeSourceFile('project(pitar VERSION 1.0)\n') as f:
        with BlockExtractor(f, 'project(', braces='()', fn_header_ends_with_opening_brace=True) as b:
            b.add_to_end('LANGUAGES CXX')
        _eq(
            '")" mid-line',
            f.get_text(),
            '# PITAR_VERSION = "1.2.3"\nproject(pitar VERSION 1.0\n    LANGUAGES CXX\n)\n',
        )


@_test
def block_add_open_child_guard() -> None:
    _use_test_version()
    with TestCPPSourceFile(NEST_SRC) as f:
        with BlockExtractor(f, 'void outer()') as o:
            with BlockExtractor(o, 'void inner()'):
                _raises('add_to_start on an outer block with an open child', RuntimeError, lambda: o.add_to_start('x'))
                _raises('add_to_end on an outer block with an open child', RuntimeError, lambda: o.add_to_end('x'))


# ================================================================================================
# Versions
# ================================================================================================


@_test
def version_reading() -> None:
    with tempfile.TemporaryDirectory() as d:
        h = Path(d) / 'v.h.in'
        h.write_text(
            'inline const std::string PIPEDAL_VERSION = std::string{"PiPedal v"} + std::string("@PROJECT_VERSION@");\n'
            'inline const std::string PITAR_TESTED_AGAINST = "2.0.111";\n'
            'inline const std::string PITAR_VERSION = "0.8.1";\n'
        )
        _eq('PITAR_VERSION', read_version_from_cpp('PITAR_VERSION', h), '0.8.1')
        _eq('tested-against', read_version_from_cpp('PITAR_TESTED_AGAINST', h), '2.0.111')
        _raises('missing variable', PatchAbort, lambda: read_version_from_cpp('NOPE', h))
        _eq('load sets the marker version', load_version_from_cpp('PITAR_VERSION', h), '0.8.1')
        _eq('marker text', lib.PATCH_CPP_COMMENT, '// PITAR_VERSION = "0.8.1"')
        _eq('cmake marker text', lib.PATCH_CMAKE_COMMENT, '# PITAR_VERSION = "0.8.1"')
    _use_test_version()


@_test
def cmake_project_version() -> None:
    with tempfile.TemporaryDirectory() as d:
        c = Path(d) / 'CMakeLists.txt'
        c.write_text(
            'cmake_minimum_required(VERSION 3.16.0)\nproject(pipedal \n    VERSION 2.0.111\n    DESCRIPTION "x"\n)\n'
        )
        _eq('project version', read_cmake_project_version(c), '2.0.111')
        c.write_text('project(pipedal)\n')
        _raises('no VERSION', LookupError, lambda: read_cmake_project_version(c))


@_test
def cmake_project_version_of_patched_file() -> None:
    # reading the version must not depend on whether the file has already been patched
    _use_test_version()
    with tempfile.TemporaryDirectory() as d:
        c = Path(d) / 'CMakeLists.txt'
        c.write_text('# PITAR_VERSION = "1.2.3"\n\nproject(pipedal VERSION 2.0.111)\n')
        try:
            v = read_cmake_project_version(c)
        except PatchSuccess:
            raise _Failure('reading the version of an already-patched CMakeLists.txt raised PatchNotNeeded')
        _eq('version', v, '2.0.111')


@_test
def version_reading_skips_comments_and_other_names() -> None:
    with tempfile.TemporaryDirectory() as d:
        h = Path(d) / 'v.h.in'
        h.write_text(
            '// inline const std::string PITAR_VERSION = "0.9.3";\n'
            '/*\ninline const std::string PITAR_VERSION = "0.9.4";\n*/\n'
            'inline const std::string OLD_PITAR_VERSION = "0.9.5";\n'
            'inline const std::string PITAR_VERSION = "2.0.0";\n'
        )
        _eq(
            'the assignment outside comments, to exactly that name', read_version_from_cpp('PITAR_VERSION', h), '2.0.0'
        )


@_test
def patch_pipedal_reports_unreadable_versions() -> None:
    with tempfile.TemporaryDirectory() as d:
        pitar_src, pipedal = Path(d), Path(d) / 'pipedal'
        (pitar_src / 'src/common').mkdir(parents=True)
        pipedal.mkdir()
        (pipedal / 'CMakeLists.txt').write_text('project(pipedal VERSION 2.0.111)\n')
        (pitar_src / 'src/common/pitarVersion.h.in').write_text('#define PITAR_VERSION "@PROJECT_VERSION@"\n')
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            e = _raises('exits', SystemExit, lambda: patches.patch_pipedal(str(pitar_src), str(pipedal), '-dry'))
        _eq('exit status', e.code, 1)  # type: ignore[attr-defined]
        _true(f'clear message, not a traceback\n{out.getvalue()}', "Failed to read Pitar's versions" in out.getvalue())
        (pitar_src / 'src/common/pitarVersion.h.in').unlink()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            _raises(
                'exits when the header is missing',
                SystemExit,
                lambda: patches.patch_pipedal(str(pitar_src), str(pipedal), '-dry'),
            )
        _true('same message for a missing header', "Failed to read Pitar's versions" in out.getvalue())


# ================================================================================================
# try_patches
# ================================================================================================


@_test
def try_patches_results() -> None:
    def ok(is_test: bool, debug_flag: bool) -> None:
        pass

    def aborts(is_test: bool, debug_flag: bool) -> None:
        raise PatchAbort('nope')

    def already(is_test: bool, debug_flag: bool) -> None:
        raise PatchNotNeeded(Path('x.cpp'))

    for pitar_debug in False, True:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            _true(f'all good (PITAR_DEBUG={pitar_debug})', try_patches('G', [ok, already], True, pitar_debug))
            _true(
                f'one abort fails the group (PITAR_DEBUG={pitar_debug})',
                not try_patches('G', [ok, aborts], False, pitar_debug),
            )
        text = out.getvalue()
        _true(f'dry run wording (PITAR_DEBUG={pitar_debug})', 'Patch ok: Can be applied' in text)
        _true(f'real run wording (PITAR_DEBUG={pitar_debug})', 'Patch ok: Successful' in text)
        _true(f'already patched counts as success (PITAR_DEBUG={pitar_debug})', 'is already patched' in text)


# ================================================================================================
# Real patches against a throwaway copy of PiPedal (only with -lib-test <pitar-src> <pipedal>)
# ================================================================================================

PIPEDAL_FILES = [
    'CMakeLists.txt',
    'install.sh',
    'debian/postinst',
    'src/CMakeLists.txt',
    'src/AlsaDriver.cpp',
    'src/PiPedalModel.hpp',
    'src/PiPedalModel.cpp',
    'src/Curl.cpp',
    'PiPedalCommon/src/SysExec.cpp',
]

# text that must appear exactly this many times in a file after patching
EXPECT_AFTER_PATCH = {
    'src/PiPedalModel.cpp': [
        ('#include "pitar.h"', 1),
        ('pitar::start(*this, mutex);', 1),
        ('pitar::close();', 2),
        ('pitar::on_pedalboard_changed();', 1),
        ('pitar::on_pedal_value_changed();', 1),
        ('pitar::on_update_status_changed(updateStatus);', 1),
        ('bool PiPedalModel::RequestShutdown(bool restart)', 1),
        ('return GetAdminClient().RequestShutdown(restart);', 1),
    ],
    'src/PiPedalModel.hpp': [('bool RequestShutdown(bool restart);', 1)],
    'src/AlsaDriver.cpp': [
        ('#include "audio/pitarAudio.h"', 1),
        ('pitar::audio::apply_differential_audio(this->deviceCaptureBuffers, framesRead);', 1),
    ],
    'src/Curl.cpp': [('_exit(EXIT_FAILURE);', 3)],
    'PiPedalCommon/src/SysExec.cpp': [('_exit(-1);', 1)],
    'src/CMakeLists.txt': [
        ('${PITAR_SOURCES}', 1),
        ('${LGPIO_LIB}', 2),
        ('configure_file(common/pitarVersion.h.in common/pitarVersion.h @ONLY)', 1),
        ('tmpfiles', 0),  # /etc/pitar is made by install.sh and the .deb's postinst
        ('    audio/pitarAudio.cpp audio/pitarAudio.h', 2),  # PITAR_SOURCES and pipedal_latency_test
        ('pipedaladmind PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}', 0),  # v1's admin daemon patch is gone
    ],
    'CMakeLists.txt': [
        ('-Release.Pitar")', 1),
        ('if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")', 1),
        ('add_compile_options(-mcpu=cortex-a76)', 1),
        ('${PROJECT_SOURCE_DIR}/src/udev/90-pitar-power-led.rules DESTINATION /usr/lib/udev/rules.d/', 1),
    ],
    'debian/postinst': [
        ('\ninstall -d -m 0755 -o pitar -g pitar /etc/pitar', 1),
        ('    install -m 0644 -o pitar -g pitar /dev/null /etc/pitar/config.txt', 1),
        ('    groupadd --system pitar-led', 1),
        ('    if usermod -aG pitar-led pipedal_d; then', 1),
        ('\nudevadm control --reload-rules', 1),
        ('    systemctl try-restart pipedald.service', 1),
    ],
    'install.sh': [
        ('sudo install -d -m 0755 -o pitar -g pitar /etc/pitar', 1),
        ('sudo install -m 0644 -o pitar -g pitar /dev/null /etc/pitar/config.txt', 1),
        ('sudo groupadd --system pitar-led', 1),
        ('if sudo usermod -aG pitar-led pipedal_d; then', 1),
        ('sudo udevadm control --reload-rules', 1),
        ('sudo systemctl try-restart pipedald.service', 1),
    ],
}

MANDATORY = tuple(patches.MANDATORY)

_TREE: dict[str, Path] = {}

_PITAR_MARKER = re.compile(r'^(?://|#) ?PITAR_VERSION = "[^"]*"$', re.MULTILINE)


def _tree_problem(pitar_dir: Path, pipedal_dir: Path) -> str | None:
    """Why the PiPedal-tree tests can't use these dirs, or None if they can. They need Pitar's project dir
    and an unpatched PiPedal checkout: in a patched one, every patch reports "already patched"."""

    if not (pitar_dir / 'src/common/pitarVersion.h.in').is_file():
        return f'Not a Pitar project dir (missing src/common/pitarVersion.h.in): {pitar_dir}'
    for rel in PIPEDAL_FILES:
        if not (pipedal_dir / rel).is_file():
            return f'Not a PiPedal checkout (missing {rel}): {pipedal_dir}'
    if any(_PITAR_MARKER.search((pipedal_dir / rel).read_text('utf-8')) for rel in PIPEDAL_FILES):
        return f'{pipedal_dir} is already patched by Pitar; the tree tests need an unpatched checkout'
    return None


def _copy_pipedal(dest: Path) -> None:
    for rel in PIPEDAL_FILES:
        (dest / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(_TREE['pipedal'] / rel, dest / rel)


def _run_patches(dest: Path, is_test: bool, pitar_debug: bool) -> tuple[bool, str]:
    patches.PIPEDAL_DIR = dest
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        ok = try_patches('Mandatory', MANDATORY, is_test, pitar_debug)
    return ok, out.getvalue()


def _tree_test(fn: Callable[[], None]) -> Callable[[], None]:
    fn.__dict__['needs_tree'] = True
    return fn


@_test
@_tree_test
def tree_patch_applies_once() -> None:
    load_version_from_cpp('PITAR_VERSION', _TREE['pitar'] / 'src/common/pitarVersion.h.in')
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            dest = Path(d)
            _copy_pipedal(dest)
            before = {rel: (dest / rel).read_text() for rel in PIPEDAL_FILES}
            ok, out = _run_patches(dest, True, pitar_debug)
            _true(f'dry run succeeds (PITAR_DEBUG={pitar_debug})\n{out}', ok)
            _true(
                f'dry run changed nothing (PITAR_DEBUG={pitar_debug})',
                all((dest / r).read_text() == before[r] for r in PIPEDAL_FILES),
            )
            ok, out = _run_patches(dest, False, pitar_debug)
            _true(f'patch succeeds (PITAR_DEBUG={pitar_debug})\n{out}', ok)
            for rel, checks in EXPECT_AFTER_PATCH.items():
                text = (dest / rel).read_text()
                _true(
                    f'{rel} has the marker (PITAR_DEBUG={pitar_debug})',
                    lib.PATCH_CPP_COMMENT in text or lib.PATCH_CMAKE_COMMENT in text,
                )
                for needle, n in checks:
                    _eq(f'{rel}: occurrences of {needle!r} (PITAR_DEBUG={pitar_debug})', text.count(needle), n)
            after = {rel: (dest / rel).read_text() for rel in PIPEDAL_FILES}
            ok, out = _run_patches(dest, False, pitar_debug)
            _true(f'second run succeeds (PITAR_DEBUG={pitar_debug})\n{out}', ok)
            _true(
                f'second run reports already patched (PITAR_DEBUG={pitar_debug})',
                out.count('is already patched') == len(MANDATORY),
            )
            _true(
                f'second run changed nothing (PITAR_DEBUG={pitar_debug})',
                all((dest / r).read_text() == after[r] for r in PIPEDAL_FILES),
            )


@_test
@_tree_test
def tree_refuses_other_version() -> None:
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            dest = Path(d)
            _copy_pipedal(dest)
            set_version('PITAR_VERSION', '0.0.1')
            _run_patches(dest, False, pitar_debug)
            patched = {rel: (dest / rel).read_text() for rel in PIPEDAL_FILES}
            set_version('PITAR_VERSION', '0.0.2')
            ok, out = _run_patches(dest, True, pitar_debug)
            _true(
                f'a tree patched by another version is refused (PITAR_DEBUG={pitar_debug})',
                not ok and 'outdated patch version' in out,
            )
            _true(
                f'and left alone (PITAR_DEBUG={pitar_debug})',
                all((dest / r).read_text() == patched[r] for r in PIPEDAL_FILES),
            )


@_test
@_tree_test
def tree_refuses_missing_site() -> None:
    load_version_from_cpp('PITAR_VERSION', _TREE['pitar'] / 'src/common/pitarVersion.h.in')
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            dest = Path(d)
            _copy_pipedal(dest)
            f = dest / 'src/AlsaDriver.cpp'
            f.write_text(f.read_text().replace('(this->*copyInputFn)(framesRead);', '(this->*copyInputFn)(n);'))
            ok, out = _run_patches(dest, True, pitar_debug)
            _true(
                f'missing injection site refused (PITAR_DEBUG={pitar_debug})',
                not ok and '_patch_alsadriver: FAILED' in out,
            )


def _patch_pipedal_output(pipedal_dir: Path) -> str:
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        try:
            patches.patch_pipedal(str(_TREE['pitar']), str(pipedal_dir), '-dry')
        except SystemExit:
            pass
    return out.getvalue()


@_test
@_tree_test
def tree_version_warning() -> None:
    with tempfile.TemporaryDirectory() as d:
        dest = Path(d)
        _copy_pipedal(dest)
        c = dest / 'CMakeLists.txt'
        text = re.sub(r'(project\([^)]*?VERSION )\d+\.\d+\.\d+', r'\g<1>9.9.9', c.read_text(), count=1)
        c.write_text(text)
        out = _patch_pipedal_output(dest)
        _true('an untested PiPedal version is warned about', 'WARNING' in out and '9.9.9' in out)


@_test
@_tree_test
def tree_refusal_message() -> None:
    with tempfile.TemporaryDirectory() as d:
        dest = Path(d)
        _copy_pipedal(dest)
        f = dest / 'src/AlsaDriver.cpp'
        f.write_text(f.read_text().replace('(this->*copyInputFn)(framesRead);', '(this->*copyInputFn)(n);'))
        out = _patch_pipedal_output(dest)
        _true('refusal printed', 'would not succeed' in out)
        _true(
            'suggested checkout command is valid',
            re.search(r'git checkout v\d', out) is not None and 'checkout -v' not in out,
        )


@_test
@_tree_test
def tree_refusal_message_react_config() -> None:
    with tempfile.TemporaryDirectory() as d:
        dest = Path(d)
        _copy_pipedal(dest)
        f = dest / 'src/AlsaDriver.cpp'
        f.write_text(f.read_text().replace('(this->*copyInputFn)(framesRead);', '(this->*copyInputFn)(n);'))
        out = _patch_pipedal_output(dest)
        _true('restore steps include ./react-config', './react-config' in out)


def _patched_copy(dest: Path, pitar_debug: bool) -> dict[str, str]:
    """Patches a copy of the PiPedal files in dest and returns their texts."""
    load_version_from_cpp('PITAR_VERSION', _TREE['pitar'] / 'src/common/pitarVersion.h.in')
    _copy_pipedal(dest)
    ok, out = _run_patches(dest, False, pitar_debug)
    _true(f'patch succeeds\n{out}', ok)
    return {rel: (dest / rel).read_text() for rel in PIPEDAL_FILES}


@_test
@_tree_test
def tree_shell_scripts_keep_their_shebang() -> None:
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            texts = _patched_copy(Path(d), pitar_debug)
            for rel in ('install.sh', 'debian/postinst'):
                first = texts[rel].split('\n', 1)[0]
                _true(
                    f'{rel} still starts with its #! line (got {first!r}) (PITAR_DEBUG={pitar_debug})',
                    first.startswith('#!'),
                )
                _true(f'{rel} has the marker (PITAR_DEBUG={pitar_debug})', lib.PATCH_SHELL_COMMENT in texts[rel])


@_test
@_tree_test
def tree_shell_scripts_parse() -> None:
    bash = shutil.which('bash')
    _true('bash is installed', bash is not None)
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            _patched_copy(Path(d), pitar_debug)
            for rel in ('install.sh', 'debian/postinst'):
                r = subprocess.run(
                    [bash or 'bash', '-n', str(Path(d) / rel)], check=False, capture_output=True, text=True
                )
                _eq(f'bash -n {rel}: {r.stderr.strip()} (PITAR_DEBUG={pitar_debug})', r.returncode, 0)


@_test
@_tree_test
def tree_cpu_flag_after_project() -> None:
    # -mcpu must come after project(): before it, CMAKE_SYSTEM_PROCESSOR isn't set yet
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            text = _patched_copy(Path(d), pitar_debug)['CMakeLists.txt']
            project, _, _ = extract_function_def(
                'cmake', text, 'project(', braces='()', fn_header_ends_with_opening_brace=True
            )
            _true(
                f'the -mcpu block comes after project(...) (PITAR_DEBUG={pitar_debug})',
                text.index(project) + len(project) < text.index('-mcpu'),
            )


@_test
@_tree_test
def tree_includes_before_their_first_use() -> None:
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            texts = _patched_copy(Path(d), pitar_debug)
            for rel, include in (
                ('src/PiPedalModel.cpp', '#include "pitar.h"'),
                ('src/AlsaDriver.cpp', '#include "audio/pitarAudio.h"'),
            ):
                text = texts[rel]
                _true(
                    f'{rel}: {include} before the first pitar:: (PITAR_DEBUG={pitar_debug})',
                    text.index(include) < text.index('pitar::'),
                )


@_test
@_tree_test
def tree_pitar_sources_exist() -> None:
    # every file in PITAR_SOURCES must be in Pitar's src dir, or PiPedal's CMake configure fails
    for pitar_debug in False, True:
        with tempfile.TemporaryDirectory() as d:
            text = _patched_copy(Path(d), pitar_debug)['src/CMakeLists.txt']
            m = re.search(r'^set \(PITAR_SOURCES\s(.*?)\)', text, re.MULTILINE | re.DOTALL)
            _true(f'PITAR_SOURCES is set (PITAR_DEBUG={pitar_debug})', m is not None)
            listed = re.sub(r'#.*', '', m.group(1)).split() if m else []  # comments run to the line end
            missing = [f for f in listed if not (_TREE['pitar'] / 'src' / f).is_file()]
            _true(f'PITAR_SOURCES lists {len(listed)} files (PITAR_DEBUG={pitar_debug})', len(listed) > 0)
            _eq(f"files in PITAR_SOURCES that aren't in Pitar's src dir (PITAR_DEBUG={pitar_debug})", missing, [])
    # the udev rule that the top-level CMakeLists.txt installs
    _true('src/udev/90-pitar-power-led.rules exists', (_TREE['pitar'] / 'src/udev/90-pitar-power-led.rules').is_file())


# ================================================================================================
# Runner
# ================================================================================================


def run_lib_test(*args: str) -> None:
    skip_reason = ''
    if not args:
        # the default dirs: if they can't be used, run the other tests and say why the tree tests were skipped
        if problem := _tree_problem(patches.PITAR_DIR, patches.PIPEDAL_DIR):
            skip_reason = problem
        else:
            _TREE['pitar'] = patches.PITAR_DIR
            _TREE['pipedal'] = patches.PIPEDAL_DIR
    elif len(args) == 2:
        # dirs given explicitly: refuse them if the tree tests can't use them
        pitar_dir, pipedal_dir = Path(args[0]).expanduser(), Path(args[1]).expanduser()
        if problem := _tree_problem(pitar_dir, pipedal_dir):
            print(problem)
            sys.exit(2)
        _TREE['pitar'] = pitar_dir
        _TREE['pipedal'] = pipedal_dir
    else:
        print('Usage: -lib-test [<pitar-dir> <pipedal-dir>]')
        sys.exit(2)

    print("Running patch_pipedal's internal tests")
    passed = failed = known = fixed = skipped = 0
    saved_dir = patches.PIPEDAL_DIR
    for name, fn, bug in _TESTS:
        if fn.__dict__.get('needs_tree') and not _TREE:
            skipped += 1
            continue
        _use_test_version()
        try:
            fn()
            ok, err = True, ''
        except _Failure as e:
            ok, err = False, str(e)
        except Exception as e:
            ok, err = False, f'unexpected {type(e).__name__}: {e}'
        if bug is None:
            if ok:
                passed += 1
                print(f'  PASS       {name}')
            else:
                failed += 1
                print(f'  FAIL       {name}\n      {err}')
        else:
            if ok:
                fixed += 1
                print(f'  FIXED      {name} (remove @_known_bug: {bug})')
            else:
                known += 1
                print(f'  KNOWN BUG  {name}: {bug}')
    patches.PIPEDAL_DIR = saved_dir

    print(
        f'\n{passed} passed, {failed} failed, {known} known bugs, {fixed} known bugs now fixed'
        + (f', {skipped} PiPedal-tree tests skipped' if skipped else '')
    )
    if skip_reason:
        print(f'Tree tests skipped: {skip_reason}')
    if failed:
        print('One or more tests failed.')
        sys.exit(1)
    print('All tests passed.')
    sys.exit(0)
