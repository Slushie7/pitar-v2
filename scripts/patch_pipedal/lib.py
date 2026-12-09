import re
import shutil
import sys
from collections.abc import Callable, Iterable, Iterator
from pathlib import Path
from typing import Self

from .common import (
    CodeNotFound,
    IOFailure,
    PatchAbort,
    PatchFunction,
    PatchMismatch,
    PatchNotNeeded,
    PatchSuccess,
    ReMode,
    SourceType,
)
from .text_manip import append_code, assert_contains_count, contains, extract_function_def, prepend_code, replace_code

_VERSION_FORMAT_RE = r'[0-9]+\.[0-9]+\.[0-9]+'

PATCH_VER_VAR: str = 'PATCH_VER'
PATCH_VER: str = '1.0.0'

# patterns for reading version comments previously injected
PATCH_CPP_PAT: re.Pattern[str]
PATCH_CMAKE_PAT: re.Pattern[str]
PATCH_SHELL_PAT: re.Pattern[str]

# patterns for finding where to inject the PATCH_VER comment
PATCH_CPP_INJECT_AT = re.compile(r'(?:(?:[ \t]*\n)*[ \t]*(?://[^\n]*|/\*(?:[^*]|\*(?!/))*\*/)[ \t]*\n)*')
PATCH_CMAKE_INJECT_AT = re.compile(r'\A')
PATCH_SHELL_INJECT_AT = re.compile(r'(?:\A#!.*$\n?)?', flags=re.MULTILINE)

# comments to inject at the site identified by *_INJECT_AT
PATCH_CPP_COMMENT: str = '// PATCH_VER = "1.0.0"'
PATCH_CMAKE_COMMENT: str = '# PATCH_VER = "1.0.0"'
PATCH_SHELL_COMMENT: str = '# PATCH_VER = "1.0.0"'


def _get_ver_pat(version_var_name: str) -> str:
    return rf'{re.escape(version_var_name)} ?= ?"({_VERSION_FORMAT_RE})"'


def set_version(version_var_name: str, version_str: str) -> None:
    global \
        PATCH_VER_VAR, \
        PATCH_VER, \
        PATCH_CPP_PAT, \
        PATCH_CMAKE_PAT, \
        PATCH_SHELL_PAT, \
        PATCH_CPP_COMMENT, \
        PATCH_CMAKE_COMMENT, \
        PATCH_SHELL_COMMENT

    PATCH_VER_VAR = version_var_name
    PATCH_VER = version_str

    PATCH_CPP_PAT = re.compile(rf'^// ?{_get_ver_pat(version_var_name)}$', flags=re.MULTILINE)
    PATCH_CMAKE_PAT = re.compile(rf'^# ?{_get_ver_pat(version_var_name)}$', flags=re.MULTILINE)
    PATCH_SHELL_PAT = re.compile(rf'(?:\A#!.*$\n?)?^# ?{_get_ver_pat(version_var_name)}$', flags=re.MULTILINE)

    inject_base = f'{PATCH_VER_VAR} = "{PATCH_VER}"'
    PATCH_CPP_COMMENT = '// ' + inject_base
    PATCH_CMAKE_COMMENT = '# ' + inject_base
    PATCH_SHELL_COMMENT = '# ' + inject_base


set_version('PATCH_VER', '1.0.0')  # defaults


def read_version_from_cpp(version_var_name: str, file: Path) -> str:
    text = file.read_text('utf-8')

    m = re.search(rf'{_get_ver_pat(version_var_name)};', text)
    if not m:
        raise PatchAbort(f'Failed to extract {version_var_name} from {file}')

    version_str = m.group(1)

    return version_str


def load_version_from_cpp(version_var_name: str, file: Path) -> str:
    version_str = read_version_from_cpp(version_var_name, file)

    set_version(version_var_name, version_str)

    return version_str


def read_cmake_project_version(file: Path) -> str:
    with SourceFile(file, True, 'cmake', patch=False) as cml:
        with BlockExtractor(cml, 'project(', braces='()', fn_header_ends_with_opening_brace=True) as proj:
            if m := re.search(r'VERSION ([0-9]+\.[0-9]+\.[0-9]+)', proj.get_text()):
                return m.group(1)

    raise LookupError(f'Failed to extract cmake project version from {file}')


class SourceFile:
    def __init__(self, file: str | Path, is_test: bool, source_type: SourceType, patch: bool = True) -> None:
        self._path = Path(file)

        self._source = None
        self._is_test = is_test
        self._source_type: SourceType = source_type
        self._open_children: int = 0

        try:
            with open(self._path, encoding='utf-8') as f:
                self._text: str = f.read().replace('\r\n', '\n')
        except OSError as e:
            raise IOFailure(self._path, 'read', e)

        if patch:
            self._add_patch_comment()

    def _add_patch_comment(self) -> None:
        def _check_patch_ver(pat: re.Pattern[str]) -> None:
            if m := pat.search(self._text):
                ver = m.group(1)
                if ver == PATCH_VER:
                    raise PatchNotNeeded(self._path)
                raise PatchMismatch(self._path)

        if self._source_type == 'cpp':
            _check_patch_ver(PATCH_CPP_PAT)
        elif self._source_type == 'cmake':
            _check_patch_ver(PATCH_CMAKE_PAT)
        elif self._source_type == 'shell':
            _check_patch_ver(PATCH_SHELL_PAT)
        else:
            raise ValueError(f'Unhandled source_type "{self._source_type}" for file {self._path}')

        pat: re.Pattern[str]
        patch_ver_comment: str
        if self._source_type == 'cpp':
            pat = PATCH_CPP_INJECT_AT
            patch_ver_comment = PATCH_CPP_COMMENT
        elif self._source_type == 'cmake':
            pat = PATCH_CMAKE_INJECT_AT
            patch_ver_comment = PATCH_CMAKE_COMMENT
        elif self._source_type == 'shell':
            pat = PATCH_SHELL_INJECT_AT
            patch_ver_comment = PATCH_SHELL_COMMENT
        else:
            raise ValueError(f'Unhandled source_type "{self._source_type}" for file {self._path}')

        m = pat.match(self._text)
        if m is None:
            raise PatchAbort(f'Failed to get insert pos for {PATCH_VER_VAR} flag in file {self._path}')

        insert_pos = m.end()
        pre = self._text[:insert_pos]
        j1 = '\n' if pre else ''
        post = self._text[insert_pos:]
        j2 = '\n' if post else ''

        self._text = f'{pre}{j1}{patch_ver_comment}{j2}{post}'

    def get_text(self) -> str:
        return self._text

    def set_text(self, new_text: str) -> None:
        self._assert_max_children(1, 'set_text')

        self._text = new_text

    def get_source_type(self) -> SourceType:
        return self._source_type

    def save(self) -> None:
        try:
            if not self._is_test:
                with open(self._path, 'w', encoding='utf-8') as f:
                    f.write(self._text)
        except OSError as e:
            raise IOFailure(self._path, 'write', e)

    def contains(self, find: str, find_mode: ReMode = 'str', re_flags: re.RegexFlag | int = 0) -> bool:
        return contains(self._text, find, find_mode, re_flags)

    def assert_contains_count(
        self, find: str, count: int, find_mode: ReMode = 'str', re_flags: re.RegexFlag | int = 0
    ) -> None:
        assert_contains_count(self._text, find, find_mode, re_flags, count)

    def _assert_max_children(self, max_children: int, fn_name: str) -> None:
        if self._open_children > max_children:
            if not max_children:
                raise RuntimeError(f'Cannot call {fn_name} on SourceFile with an open BlockExtractor')
            else:
                raise RuntimeError(
                    f'Cannot call {fn_name} on SourceFile with more than {max_children} open BlockExtractors'
                )

    def _assert_no_children(self, fn_name: str) -> None:
        return self._assert_max_children(0, fn_name)

    def replace_code(
        self,
        find: str,
        replacement: str | Callable[[re.Match[str]], str],
        indent: int = 0,
        find_mode: ReMode = 'str',
        re_flags: re.RegexFlag | int = 0,
        count: int = 1,
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('replace_code')

        self._text = replace_code(self._text, find, replacement, indent, find_mode, re_flags, count, auto_indent)

    def prepend_code(
        self,
        find: str,
        prepend: str,
        indent: int = 0,
        find_mode: ReMode = 'str',
        re_flags: re.RegexFlag | int = 0,
        spacer: str = '\n',
        count: int = 1,
        to_line_start: bool = True,
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('prepend_code')

        self._text = prepend_code(
            self._text,
            find,
            prepend,
            indent,
            find_mode,
            re_flags,
            spacer,
            count,
            to_line_start,
            auto_indent,
        )

    def append_code(
        self,
        find: str,
        append: str,
        indent: int = 0,
        find_mode: ReMode = 'str',
        re_flags: re.RegexFlag | int = 0,
        spacer: str = '\n',
        count: int = 1,
        to_line_end: bool = True,
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('append_code')

        self._text = append_code(
            self._text,
            find,
            append,
            indent,
            find_mode,
            re_flags,
            spacer,
            count,
            to_line_end,
            auto_indent,
        )

    def _child_opened(self) -> None:
        self._open_children += 1
        if self._source is not None:
            self._source._child_opened()

    def _child_closed(self) -> None:
        self._open_children -= 1
        if self._source is not None:
            self._source._child_closed()

    def __enter__(self) -> Self:
        if self._source is not None:
            self._source._child_opened()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        if self._source is not None:
            self._source._child_closed()
        if exc_type is None:
            self.save()

    def iter_block_extractors(
        self,
        fn_header: str,
        header_mode: ReMode = 'str',
        braces: str = '{}',
        implicit_first_brace: bool = False,
        start: int = 0,
        endswith: str = '',
    ) -> Iterator['BlockExtractor']:
        """Yields BlockExtractors with the given fn_header one after another until no more matches can be found."""

        while True:
            try:
                extractor = BlockExtractor(self, fn_header, header_mode, braces, implicit_first_brace, start, endswith)
                yield extractor
                start = extractor.get_source_next_pos()
            except CodeNotFound:
                return


class BlockExtractor:
    def __init__(
        self,
        source: 'SourceFile | BlockExtractor',
        fn_header: str,
        header_mode: ReMode = 'str',
        braces: str = '{}',
        fn_header_ends_with_opening_brace: bool = False,
        start: int = 0,
        endswith: str = '',
    ) -> None:
        self._source = source
        self._source_text: str = source.get_text()
        self._source_type: SourceType = source.get_source_type()
        self._open_children: int = 0
        self._braces = braces

        self._block_text: str = ''  # extracted function block within _source_text
        self._block_start = 0  # block's starting position within _source_text
        self._block_stop = 0  # block's stopping position (exclusive) within _source_text

        self._block_text, self._block_start, self._block_stop = extract_function_def(
            self._source._source_type,
            self._source_text,
            fn_header,
            header_mode,
            self._braces,
            fn_header_ends_with_opening_brace,
            start,
            endswith,
        )

        self._fn_header = fn_header[:-1] if fn_header_ends_with_opening_brace else fn_header

        self._chars_added = 0

    def get_patched_source(self) -> str:
        return f'{self._source_text[: self._block_start]}{self._block_text}{self._source_text[self._block_stop :]}'

    def get_text(self) -> str:
        return self._block_text

    def set_text(self, new_block_text: str) -> None:
        self._assert_max_children(1, 'set_text')

        self._chars_added += len(new_block_text) - len(self._block_text)
        self._block_text = new_block_text

    def get_source_next_pos(self) -> int:
        """Returns the position the BlockExtractor's last character will occupy within its source after its patch
        has been applied, plus one. This can be used to iterate BlockExtractors of a given header within a source."""
        return self._block_stop + self._chars_added

    def get_source_type(self) -> SourceType:
        return self._source_type

    def contains(self, find: str, find_mode: ReMode = 'str', re_flags: re.RegexFlag | int = 0) -> bool:
        return contains(self._block_text, find, find_mode, re_flags)

    def assert_contains_count(
        self, find: str, count: int, find_mode: ReMode = 'str', re_flags: re.RegexFlag | int = 0
    ) -> None:
        assert_contains_count(self._block_text, find, find_mode, re_flags, count)

    def _assert_max_children(self, max_children: int, fn_name: str) -> None:
        if self._open_children > max_children:
            if not max_children:
                raise RuntimeError(f'Cannot call {fn_name} on BlockExtractor with an open BlockExtractor')
            else:
                raise RuntimeError(
                    f'Cannot call {fn_name} on BlockExtractor with more than {max_children} open BlockExtractors'
                )

    def _assert_no_children(self, fn_name: str) -> None:
        return self._assert_max_children(0, fn_name)

    def replace_code(
        self,
        find: str,
        replacement: str | Callable[[re.Match[str]], str],
        indent: int = 0,
        find_mode: ReMode = 'str',
        re_flags: re.RegexFlag | int = 0,
        count: int = 1,
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('replace_code')

        initial_chars = len(self._block_text)
        self._block_text = replace_code(
            self._block_text, find, replacement, indent, find_mode, re_flags, count, auto_indent
        )
        self._chars_added += len(self._block_text) - initial_chars

    def prepend_code(
        self,
        find: str,
        prepend: str,
        indent: int = 0,
        find_mode: ReMode = 'str',
        re_flags: re.RegexFlag | int = 0,
        spacer: str = '\n',
        count: int = 1,
        to_line_start: bool = True,
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('prepend_code')

        initial_chars = len(self._block_text)
        self._block_text = prepend_code(
            self._block_text, find, prepend, indent, find_mode, re_flags, spacer, count, to_line_start, auto_indent
        )
        self._chars_added += len(self._block_text) - initial_chars

    def append_code(
        self,
        find: str,
        append: str,
        indent: int = 0,
        find_mode: ReMode = 'str',
        re_flags: re.RegexFlag | int = 0,
        spacer: str = '\n',
        count: int = 1,
        to_line_end: bool = True,
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('append_code')

        initial_chars = len(self._block_text)
        self._block_text = append_code(
            self._block_text, find, append, indent, find_mode, re_flags, spacer, count, to_line_end, auto_indent
        )
        self._chars_added += len(self._block_text) - initial_chars

    def add_to_start(
        self,
        code: str,
        indent: int = 4,
        spacer: str = '\n',
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('add_to_start')

        self.append_code(
            rf'\A{re.escape(self._fn_header)}\s*{self._braces[0]}',
            code,
            indent=indent,
            find_mode='re',
            spacer=spacer,
            to_line_end=False,
            auto_indent=auto_indent,
        )

    def add_to_end(
        self,
        code: str,
        indent: int = 4,
        spacer: str = '\n',
        auto_indent: bool = True,
    ) -> None:
        self._assert_no_children('add_to_end')

        self.prepend_code(
            rf'{self._braces[1]}\Z',
            code,
            indent=indent,
            find_mode='re',
            spacer=spacer,
            to_line_start=False,
            auto_indent=auto_indent,
        )

    def commit(self) -> None:
        self._source.set_text(self.get_patched_source())

    def _child_opened(self) -> None:
        self._open_children += 1
        if self._source is not None:
            self._source._child_opened()

    def _child_closed(self) -> None:
        self._open_children -= 1
        if self._source is not None:
            self._source._child_closed()

    def __enter__(self) -> Self:
        if self._source is not None:
            self._source._child_opened()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        if self._source is not None:
            self._source._child_closed()
        if exc_type is None:
            self.commit()


def copy_files_and_folders(src_paths: Iterable[Path], dest_dir: Path) -> None:
    for src in src_paths:
        dst = dest_dir / src.name
        is_dir = src.is_dir()
        thing = 'folder' if is_dir else 'file'
        try:
            if is_dir:
                shutil.copytree(src, dst, dirs_exist_ok=True)
            else:
                shutil.copy2(src, dst)
            print(f'  Copied {thing} "{src.name}" to {dst.parent}')
        except Exception as e:
            print(f'  Failed to copy {thing} "{src.name}" to "{dst.parent}": {e}')
            sys.exit(1)


def try_patches(group_name: str, patches: Iterable[PatchFunction], is_test: bool) -> bool:
    def try_patch(patch: Callable[[bool], None], is_test: bool) -> None:
        patch(is_test)
        if is_test:
            raise PatchSuccess('Can be applied')
        else:
            raise PatchSuccess('Successful')

    patched = True
    for patch in patches:
        try:
            try_patch(patch, is_test=is_test)
        except (PatchAbort, PatchSuccess) as e:
            print(f'  {group_name} Patch {patch.__name__}: {e}')
            if not isinstance(e, PatchSuccess):
                patched = False

    return patched
