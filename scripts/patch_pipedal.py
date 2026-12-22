import shlex
import sys
from collections.abc import Callable

from patch_pipedal import ArgumentError, patch_pipedal, run_lib_test


def print_help() -> None:
    print('Supported commands are:')
    for cmd_name, item in COMMANDS.items():
        args_fmt = item[1]
        explanation = item[2]
        print(f'    -{cmd_name}{(" " + args_fmt).rstrip()} - {explanation}')


COMMANDS: dict[str, tuple[Callable, str, str]] = {
    '-help': (print_help, '', "Display patch_pipedal's usage instructions"),
    '-patch': (patch_pipedal, '[<pitar-src-dir> <pipedal-dir>] [-dry] [-pitar-debug]', "Patch PiPedal's source files"),
    '-test': (
        lambda *args: patch_pipedal(*args + ('-dry',)),
        '[<pitar-src-dir> <pipedal-dir>]',
        "Check patchability of PiPedal's source files",
    ),
    '-lib-test': (run_lib_test, '', "Run patch_pipedal's internal tests"),
}

try:
    if __name__ == '__main__':
        if len(sys.argv) < 2:
            print_help()
            sys.exit(0)

        args: list[str] = []
        if len(sys.argv) == 2:
            for arg in sys.argv[1:]:
                args.extend(shlex.split(arg))
        else:
            args = [str(arg) for arg in sys.argv[1:]]

        print(args)
        sys.exit(1)

        cmd, *args = args

        if command_data := COMMANDS.get(cmd):
            command = command_data[0]
            command(*args)
        else:
            raise ArgumentError(f'Unknown command "{sys.argv[1]}"!')
except ArgumentError as e:
    print(e)
    print_help()
    sys.exit(2)
