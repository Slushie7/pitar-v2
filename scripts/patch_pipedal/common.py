from collections.abc import Callable
from pathlib import Path
from typing import Literal

type IOOperation = Literal['read', 'write']
type ReMode = Literal['str', 're']
type SubMode = Literal['str', 'lambda']
type SourceType = Literal['cpp', 'cmake', 'shell']
type Action = Literal['replace', 'prepend', 'append']
type WhichLine = Literal['first', 'last']
type PatchFunction = Callable[[bool, bool], None]


class ArgumentError(Exception):
    def __init__(self, *args: object) -> None:
        super().__init__(*args)


class PatchAbort(Exception):
    def __init__(self, msg: str) -> None:
        super().__init__('FAILED: ' + msg)


class IOFailure(PatchAbort):
    def __init__(self, file: Path, op: IOOperation, ex: OSError) -> None:
        super().__init__(f'Failed to {op} file {file} ({ex})')


class CountMismatch(PatchAbort):
    def __init__(self, find: str, num_matches, num_needed: int) -> None:
        if num_matches < num_needed:
            super().__init__(
                f'Found too few matches for code injection site "{find!r}" (found {num_matches}, should be {num_needed})'
            )
        else:
            super().__init__(
                f'Found too many matches for code injection site "{find!r}" (found {num_matches}, should be {num_needed})'
            )


class CodeNotFound(PatchAbort):
    def __init__(self, find: str) -> None:
        super().__init__(f'Failed to find code injection site "{find!r}"')


class PatchMismatch(PatchAbort):
    def __init__(self, file: Path) -> None:
        super().__init__(f'File has existing, outdated patch version: {file}')


class PatchSuccess(Exception):
    def __init__(self, msg: str) -> None:
        super().__init__(msg)


class PatchNotNeeded(PatchSuccess):
    def __init__(self, file: Path) -> None:
        super().__init__(f'File "{file.name}" is already patched')
