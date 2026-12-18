import inspect
from collections.abc import Callable
from pathlib import Path
from types import FrameType
from typing import Literal

type IOOperation = Literal['read', 'write']
type ReMode = Literal['str', 're']
type SubMode = Literal['str', 'lambda']
type SourceType = Literal['cpp', 'cmake', 'shell']
type Action = Literal['replace', 'prepend', 'append']
type WhichLine = Literal['first', 'last']
type PatchFunction = Callable[[bool, bool], None]


def caller_frame(caller: FrameType | None) -> FrameType | None:
    if caller:
        return caller
    if cf := inspect.currentframe():
        if cf_caller := cf.f_back:
            return cf_caller
        return cf
    return None


class ArgumentError(Exception):
    def __init__(self, *args: object) -> None:
        super().__init__(*args)


class PatchAbort(Exception):
    def __init__(self, msg: str) -> None:
        # try to figure out which patch function/line raised the exception
        fn = '?'
        lineno = '?'
        caller = inspect.currentframe()
        while caller is not None:
            fname = Path(caller.f_code.co_filename).name
            if fname == 'patches.py':
                fn = caller.f_code.co_name
                lineno = str(caller.f_lineno)
                break
            caller = caller.f_back
        super().__init__(f'FAILED [{fn}:{lineno}]: ' + msg)


class IOFailure(PatchAbort):
    def __init__(self, file: Path, op: IOOperation, ex: OSError) -> None:
        super().__init__(f'Failed to {op} file {file} ({ex})')


class CountMismatch(PatchAbort):
    def __init__(self, find: str, num_matches, num_needed: int) -> None:
        if num_matches < num_needed:
            super().__init__(
                f'Found too few matches for code injection site "{find!r}" (found {num_matches}, should be {num_needed})',
            )
        else:
            super().__init__(
                f'Found too many matches for code injection site "{find!r}" (found {num_matches}, should be {num_needed})',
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
