import bisect
import re
from collections.abc import Callable, Iterable, Iterator
from typing import Any

from .common import Action, CodeNotFound, CountMismatch, PatchAbort, ReMode, SourceType, WhichLine

NEWLINE_PAT = re.compile(r'\r\n|\n')
INDENT_PAT = re.compile(r'^[ \t]*', re.MULTILINE)
# Text that brace matching and header searches must look past: comments, string/char literals and
# (for C++) numbers. Each alternative is tried at every position in order, left to right, so whichever
# construct starts first wins (a "//" inside a string literal is part of the string, and so on).
_CPP_SKIP_PARTS = [
    r'//[^\n]*',  # line comment
    r'/\*.*?\*/',  # block comment
    r'R"(?P<delim>[^()\\\s]{0,16})\(.*?\)(?P=delim)"',  # raw string literal R"delim(...)delim"
    r'"(?:\\.|[^"\\\n])*"',  # string literal
    # Number (a C++ "pp-number"), so that the apostrophes in C++14 digit separators (1'000'000,
    # 0xFF'FF) aren't mistaken for the start of a char literal. It starts with a digit (or ".digit")
    # that doesn't continue an identifier (u8'x' is a char literal with a u8 prefix, not a number),
    # then takes letters, digits, '.', exponent signs (1e-5, 0x1p+3) and separators (' before a
    # letter or digit).
    r"(?P<num>(?<![\w.])\.?\d(?:[eEpP][+-]|'(?=\w)|[\w.])*)",
    r"'(?:\\.|[^'\\\n])*'",  # char literal
]
CPP_SKIP = '|'.join(_CPP_SKIP_PARTS)
_CMAKE_SKIP_PARTS = [
    r'#?\[(?P<eq>=*)\[.*?\](?P=eq)\]',  # bracket comment #[[...]] or bracket argument [[...]]
    r'#[^\n]*',  # line comment
    r'"(?:\\.|[^"\\])*"',  # quoted argument
]
CMAKE_SKIP = '|'.join(_CMAKE_SKIP_PARTS)
SHELL_SKIP = r'\A[^\w\W]'  # don't skip anything


def skip_pattern_for(source_type: SourceType) -> str:
    """Returns the skip pattern (comments, literals) for the given source type."""

    if source_type == 'cpp':
        return CPP_SKIP
    if source_type == 'cmake':
        return CMAKE_SKIP
    raise ValueError(f'Unhandled source_type "{source_type}"')


def find_outside_skipped(pat: re.Pattern[str], text: str, start: int, skip_pat: str) -> re.Match[str] | None:
    """Like pat.search(text, start), but ignores matches that begin inside a comment or a string/char
    literal. (Numbers are scanned past like the others but don't count as places to ignore.)"""

    # Scan the whole text from the beginning: whether a position is inside a comment or a literal
    # depends on everything before it, not just on what follows start.
    regions: list[tuple[int, int]] = []
    for m in re.compile(skip_pat, re.DOTALL).finditer(text):
        if m.groupdict().get('num') is None:
            regions.append((m.start(), m.end()))

    region_starts = [r[0] for r in regions]
    pos = start
    while (m := pat.search(text, pos)) is not None:
        # the last skipped region that starts at or before the match
        i = bisect.bisect_right(region_starts, m.start()) - 1
        if i < 0 or m.start() >= regions[i][1]:
            return m  # not inside a skipped region
        pos = regions[i][1]  # resume the search after that comment/literal
    return None


def assert_match_count(text: str, pattern: re.Pattern[str], count: int) -> None:
    if count > 0:
        num_matches = len(pattern.findall(text))
        if num_matches != count:
            raise CountMismatch(pattern.pattern, num_matches, count)
    else:
        if not pattern.search(text):
            raise CodeNotFound(pattern.pattern)


def get_indent_for(text: str, m: re.Match[str], which_line: WhichLine, adjust_by: int) -> int:
    """Returns the indentation level of the first or last line that match "m" touches."""

    if which_line == 'first':
        pos = m.start()
    elif which_line == 'last':
        # start of the match's last line (or the match start if it is a single line)
        pos = m.start() + m.group(0).rfind('\n') + 1
    else:
        raise ValueError(f'Unhandled line_type "{which_line}"')

    line_start = text.rfind('\n', 0, pos) + 1  # rfind returns -1 on the first line, giving 0
    indent_match = INDENT_PAT.match(text, line_start)
    indent_len = len(indent_match.group(0)) if indent_match else 0

    return max(0, indent_len + adjust_by)


def indent_text(s: str, indent: int, indent_first_line: bool) -> str:
    """Indent each line of the given string by the given amount. Empty lines are not indented."""

    spaces = ' ' * indent
    lines = NEWLINE_PAT.split(s)
    if not indent_first_line:
        return '\n'.join([lines[0]] + [spaces + line if line else line for line in lines[1:]])
    else:
        return '\n'.join(spaces + line if line else line for line in lines)


def do_sub_action(
    action: Action,
    m: re.Match[str],
    text: str,
    new_text: str | Callable[[re.Match[str]], str],
    action_spacer: str,
    auto_indent: bool,
    indent_anchor_line: WhichLine,
    indent_first_line: bool,
    indent_adj: int,
) -> str:
    if isinstance(new_text, Callable):
        new_text = new_text(m)

    if auto_indent:
        if action_spacer != '\n' and (action == 'prepend' or action == 'append'):
            raise ValueError(f'Auto-indent for action "{action}" requires spacer=="\\n"')

        indent = get_indent_for(text, m, indent_anchor_line, indent_adj)
        new_text = indent_text(new_text, indent, indent_first_line=indent_first_line)

    if action == 'replace':
        return new_text
    elif action == 'prepend':
        return f'{new_text}{action_spacer}{m.group(0)}'
    elif action == 'append':
        return f'{m.group(0)}{action_spacer}{new_text}'
    else:
        raise ValueError(f'Unhandled action "{action}"')


def contains(text: str, find: str, find_mode: ReMode = 'str', re_flags: re.RegexFlag | int = 0) -> bool:
    if find_mode == 'str':
        find = re.escape(find)

    pat = re.compile(find, re_flags)

    return bool(pat.search(text))


def assert_contains_count(
    text: str, find: str, find_mode: ReMode = 'str', re_flags: re.RegexFlag | int = 0, count: int = 1
) -> None:
    if find_mode == 'str':
        find = re.escape(find)

    pat = re.compile(find, re_flags)

    assert_match_count(text, pat, count)


def replace_code(
    text: str,
    find: str,
    replacement: str | Callable[[re.Match[str]], str],
    indent: int = 0,
    find_mode: ReMode = 'str',
    re_flags: re.RegexFlag | int = 0,
    count: int = 1,
    auto_indent: bool = True,
) -> str:
    if find_mode == 'str':
        find = re.escape(find)

    pat = re.compile(find, re_flags)

    assert_match_count(text, pat, count)

    return pat.sub(
        lambda m: do_sub_action('replace', m, text, replacement, '', auto_indent, 'first', False, indent),
        text,
        count=count,
    )


def prepend_code(
    text: str,
    find: str,
    prepend: str,
    indent: int = 0,
    find_mode: ReMode = 'str',
    re_flags: re.RegexFlag | int = 0,
    spacer: str = '\n',
    count: int = 1,
    to_line_start: bool = True,
    auto_indent: bool = True,
) -> str:
    if find_mode == 'str':
        find = re.escape(find)

    if to_line_start:
        LINE_START = r'(?<![^\n])[ \t]*'  # start of text or after '\n', then the line's indentation
        find = f'{LINE_START}(?:{find})'

    pat = re.compile(find, re_flags)

    assert_match_count(text, pat, count)

    return pat.sub(
        lambda m: do_sub_action('prepend', m, text, prepend, spacer, auto_indent, 'first', True, indent),
        text,
        count=count,
    )


def append_code(
    text: str,
    find: str,
    append: str,
    indent: int = 0,
    find_mode: ReMode = 'str',
    re_flags: re.RegexFlag | int = 0,
    spacer: str = '\n',
    count: int = 1,
    to_line_end: bool = True,
    auto_indent: bool = True,
) -> str:
    if find_mode == 'str':
        find = re.escape(find)

    if to_line_end:
        LINE_STOP = r'[^\n]*'
        find = f'(?:{find}){LINE_STOP}'

    pat = re.compile(find, re_flags)

    assert_match_count(text, pat, count)

    return pat.sub(
        lambda m: do_sub_action('append', m, text, append, spacer, auto_indent, 'last', True, indent),
        text,
        count=count,
    )


def iter_braces(text: str, pos: int, brace_open: str, brace_close: str, skip_pat: str) -> Iterator[re.Match[str]]:
    """Yields each brace at or after pos, ignoring any inside comments and string/char literals.

    pos must not be inside a comment or a literal (the scan starts there as if it were code)."""
    brace = rf'(?P<brace>{re.escape(brace_open)}|{re.escape(brace_close)})'
    pat = re.compile(rf'(?:{skip_pat})|{brace}' if skip_pat else brace, re.DOTALL)
    for m in pat.finditer(text, pos):
        if m.group('brace') is not None:
            yield m


# Tokens for finding a C++ function's body: comments and literals (skipped), then the punctuation that
# matters, identifiers, and any other single character.
_CPP_BODY_SCAN = re.compile(rf'(?:{CPP_SKIP})|(?P<tok>::|[(){{}}\[\];:]|\w+|\S)', re.DOTALL)


def find_cpp_body_open(text: str, header_start: int) -> int:
    """Returns the position of the '{' that opens the body of the C++ definition starting at header_start.

    Skips the braces that aren't the body: any inside parentheses or brackets (default arguments,
    noexcept(...), y(std::chrono::milliseconds{bar})) and brace-initializers in a constructor's
    member initializer list (: y{bar}, z{1}). In an initializer list the body's '{' is the one that
    directly follows a ')' or '}' that ends an initializer.

    Raises CodeNotFound if there's no body: a ';' ends the declaration first (a declaration,
    "= default;", a call statement), or a ')' or '}' closes something opened before header_start (the
    header matched a call inside an expression or a block)."""

    paren_depth = 0  # () and []
    params_closed = False  # seen a ')' back at depth 0 (the end of the parameter list)
    in_init_list = False
    init_brace_depth = 0  # inside a brace-initializer in the initializer list
    prev = ''  # previous significant token

    for m in _CPP_BODY_SCAN.finditer(text, header_start):
        tok = m.group('tok')
        if tok is None:
            if m.group('num') is not None:
                prev = 'num'
            elif not m.group(0).startswith('/'):
                prev = 'literal'  # a string or char literal (comments leave prev alone)
            continue

        if init_brace_depth:
            if tok == '{':
                init_brace_depth += 1
            elif tok == '}':
                init_brace_depth -= 1
        elif tok in '([':
            paren_depth += 1
        elif tok in ')]':
            if paren_depth == 0:
                # closes something opened before the header: the match is inside an expression (a call)
                raise CodeNotFound(f'{{ (an unmatched "{tok}" at position {m.start()} comes first)')
            paren_depth -= 1
            if paren_depth == 0 and tok == ')':
                params_closed = True
        elif paren_depth == 0:
            if tok == '}':
                # closes a block that was open before the header: the match is inside it (a call)
                raise CodeNotFound(f'{{ (an unmatched "}}" at position {m.start()} comes first)')
            elif tok == ':' and params_closed:
                in_init_list = True
            elif tok == ';':
                raise CodeNotFound(f'{{ (a ";" at position {m.start()} ends the declaration first)')
            elif tok == '{':
                if not in_init_list or prev in (')', '}'):
                    return m.start()
                init_brace_depth = 1  # a brace-initializer, such as y{bar}

        prev = tok

    raise CodeNotFound('{ (the opening brace of the body)')


def extract_function_def(
    source_type: SourceType,
    text: str,
    fn_header: str,
    header_mode: ReMode = 'str',
    braces: str = '{}',
    fn_header_ends_with_opening_brace: bool = False,
    start: int = 0,
    endswith: str = '',
) -> tuple[str, int, int]:
    """Extracts the full function block for the method with given function header.

    The header is matched only outside comments and string/char literals.

    Returns the function text (including its opening/closing braces) and its start/stop positions within the given text."""

    if source_type == 'shell':
        raise ValueError('"shell" SourceType is not currently supported by extract_function_def')

    if len(braces) != 2:
        raise ValueError('braces must include both the opening and closing brace characters (e.g. "{}" or "()")')

    BRACE_OPEN, BRACE_CLOSE = braces

    # locate the function header
    if header_mode == 'str':
        fn_header = re.escape(fn_header)

    skip_pat = skip_pattern_for(source_type)

    find_cpp_body = source_type == 'cpp' and braces == '{}' and not fn_header_ends_with_opening_brace
    header_pat = re.compile(fn_header)
    body_open: int | None = None

    # the first match that isn't inside a comment or a string/char literal (for C++, the first one
    # with a body: a declaration of the same function is skipped)
    while True:
        m = find_outside_skipped(header_pat, text, start, skip_pat)
        if m is None:
            with_body = ' with a body' if find_cpp_body else ''
            raise CodeNotFound(f'Failed to find function header "{fn_header!r}"{with_body}')
        if not find_cpp_body:
            break
        try:
            body_open = find_cpp_body_open(text, m.start())
            break
        except CodeNotFound:
            start = m.end()

    def_start = m.start()
    def_stop: int | None = None
    header_stop = m.end()

    # iterate through the braces in the text until we find the closing brace
    brace_iter = iter_braces(text, header_stop, BRACE_OPEN, BRACE_CLOSE, skip_pat)

    try:
        if not fn_header_ends_with_opening_brace:
            if body_open is not None:
                # skip braces in parentheses and in a constructor's initializer list
                brace_iter = iter_braces(text, body_open + 1, BRACE_OPEN, BRACE_CLOSE, skip_pat)
            else:
                # first opening brace was not included in the fn_header - find it
                first_brace = next(brace_iter)
                if first_brace.group(0) != BRACE_OPEN:
                    raise PatchAbort(f'Malformed function block for "{fn_header!r}" (incorrect opening brace)')
        depth = 1
        while True:
            next_brace = next(brace_iter)
            if next_brace.group(0) == BRACE_OPEN:
                depth += 1
            else:  # BRACE_CLOSE
                depth -= 1
                if depth == 0:
                    # found the brace that closes the first opening brace
                    def_stop = next_brace.end()
                    break
    except StopIteration:
        raise PatchAbort(f'Failed to find closing brace for "{fn_header!r}"')

    if def_stop is None:
        raise PatchAbort(f'Failed to find closing brace for "{fn_header!r}"')

    # handle the 'endswith' arg
    if text[def_stop : def_stop + len(endswith)] != endswith:
        raise PatchAbort(f'Failed to find ending "{endswith}" for "{fn_header!r}"')
    def_stop += len(endswith)

    # extract the full function definition and return it with its position in the text
    block = text[def_start:def_stop]
    return block, def_start, def_start + len(block)


# A preprocessor directive: '#' as the first thing on a line, through the end of its logical line
# (backslash-newline continues it, and a block comment that starts on the line is consumed whole, so
# the match never ends inside a comment).
_DIRECTIVE = (
    r'(?P<dir>^(?P<dir_indent>[ \t]*)\#[ \t]*(?P<dir_name>\w*)'
    r'(?P<dir_rest>(?:/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\\\n|[^\n])*))'
)
_INCLUDE_SCAN = re.compile(rf'(?:{CPP_SKIP})|{_DIRECTIVE}|(?P<brace>[{{}}])', re.MULTILINE | re.DOTALL)
_DIRECTIVE_ARG = re.compile(r'\s*(\w+)')
# extern "C" (or "C++") right before a '{': a linkage block, not code
_EXTERN_C_BEFORE = re.compile(r'\bextern\s*"C(?:\+\+)?"\s*\Z')


def find_include_insert_pos(text: str) -> tuple[int, str]:
    """Returns where to insert after the last #include that's always compiled and comes before any
    code, and that #include's indentation.

    An #include counts only if it's outside every #if/#ifdef/#ifndef section (an include guard that
    wraps the whole file doesn't count as one, even after a #pragma once), outside every brace
    (extern "C" { ... }, a namespace), and before the first top-level '{' that isn't an
    extern "C" block: an #include further down the file would come after code that may need what it
    declares. Directives inside comments and string literals are ignored. The position is the end of
    the #include's logical line, so inserting "\n" + code there never lands inside a comment that
    starts on that line. Raises CodeNotFound if no #include qualifies."""

    cond_stack: list[int] = []  # start of each open #if/#ifdef/#ifndef
    brace_depth = 0
    code_started = False
    directives: list[tuple[str, str, int]] = []  # (name, first argument, start), in order
    first_cond: int | None = None  # index in directives of the first #if/#ifdef/#ifndef
    first_cond_closed_at: int | None = None  # index in directives of the #endif that closed it
    candidates: list[tuple[int, str, tuple[int, ...]]] = []  # (insert pos, indent, cond_stack)

    for m in _INCLUDE_SCAN.finditer(text):
        if m.group('brace') is not None:
            if m.group('brace') == '{':
                if brace_depth == 0 and not _EXTERN_C_BEFORE.search(text, max(0, m.start() - 64), m.start()):
                    code_started = True
                brace_depth += 1
            else:
                brace_depth = max(0, brace_depth - 1)
            continue
        if m.group('dir') is None:
            continue  # a comment or literal

        name = m.group('dir_name')
        arg_m = _DIRECTIVE_ARG.match(m.group('dir_rest'))
        directives.append((name, arg_m.group(1) if arg_m else '', m.start()))

        if name in ('if', 'ifdef', 'ifndef'):
            if first_cond is None:
                first_cond = len(directives) - 1
            cond_stack.append(m.start())
        elif name == 'endif' and cond_stack:
            opened_at = cond_stack.pop()
            if first_cond is not None and opened_at == directives[first_cond][2]:
                first_cond_closed_at = len(directives) - 1
        elif name == 'include' and brace_depth == 0 and not code_started:
            candidates.append((m.end(), m.group('dir_indent'), tuple(cond_stack)))

    # an include guard: the first conditional is #ifndef X, only #pragma directives come before it, the
    # next directive is #define X, and its #endif is the file's last directive
    solid: list[tuple[int, ...]] = [()]
    if first_cond is not None and first_cond + 1 < len(directives):
        name, arg, start = directives[first_cond]
        if (
            name == 'ifndef'
            and all(d[0] == 'pragma' for d in directives[:first_cond])
            and directives[first_cond + 1][:2] == ('define', arg)
            and first_cond_closed_at == len(directives) - 1
        ):
            solid.append((start,))

    for pos, indent, stack in reversed(candidates):
        if stack in solid:
            return pos, indent

    raise CodeNotFound('#include before any code, outside every #if section and brace')


def pretty_list(items: Iterable[Any], conjunction: str = 'and', truncate: int | None = None, quotes: str = '"') -> str:
    """Returns a comma-separated string containing the string representation of the given items with each item
    surrounded by `quotes` and truncated with an ellipsis if `truncate` is set. The last item is separated from the
    others with `conjunction`."""

    def truncate_and_quote(item: Any) -> str:
        """Returns the string representation of `item`, surrounded by `quotes`, truncated with an ellipsis if
        `truncate` is set"""
        s = f'{item}'
        if truncate is None or len(s) < truncate:
            return f'{quotes}{s}{quotes}'
        max_len = max(0, truncate - 3)  # string+ellipsis must be <= truncate
        return f'{quotes}{s[:max_len]}...{quotes}'

    values: list[str] = [truncate_and_quote(item) for item in items]
    if not values:
        return ''
    if len(values) == 1:
        return f'{quotes}{values[0]}{quotes}'
    if len(values) == 2:
        return f'{quotes}{values[0]}{quotes} and {quotes}{values[1]}{quotes}'
    return ', '.join(values[:-1]) + f', {conjunction} {values[-1]}'
