import re
import sys
from pathlib import Path

from .common import ArgumentError, PatchAbort, PatchFunction
from .lib import (
    BlockExtractor,
    SourceFile,
    copy_files_and_folders,
    load_version_from_cpp,
    read_cmake_project_version,
    read_version_from_cpp,
    try_patches,
)
from .text_manip import pretty_list

PITAR_DIR: Path = Path('~/pitar-v2').expanduser()
PIPEDAL_DIR: Path = Path('~/pipedal').expanduser()


def _patch_alsadriver(is_test: bool, debug_flag: bool) -> None:
    """Adds required header and adds differential audio processing"""

    with SourceFile(PIPEDAL_DIR / 'src/AlsaDriver.cpp', is_test, 'cpp') as file:
        file.add_include('#include "audio/pitarAudio.h"')

        with BlockExtractor(file, 'PIPEDAL_NON_INLINE void AudioThread()') as at:
            at.append_code(
                '(this->*copyInputFn)(framesRead);',
                'pitar::audio::apply_differential_audio(this->deviceCaptureBuffers, framesRead);',
            )


def _patch_pipedalmodel_hpp(is_test: bool, debug_flag: bool) -> None:
    with SourceFile(PIPEDAL_DIR / 'src/PiPedalModel.hpp', is_test, 'cpp') as file:
        file.replace_code(
            'void RequestShutdown(bool restart);',
            'bool RequestShutdown(bool restart);',
        )


def _patch_pipedalmodel_cpp(is_test: bool, debug_flag: bool) -> None:
    """Adds required header, Pitar's hooks (start, close, pedalboard and update status changes), and makes
    RequestShutdown report whether the request was sent"""

    with SourceFile(PIPEDAL_DIR / 'src/PiPedalModel.cpp', is_test, 'cpp') as file:
        file.add_include('#include "pitar.h"')

        # patch PiPedalModel::Load
        with BlockExtractor(file, 'void PiPedalModel::Load()') as load:
            # inject pitar::start hook
            load.add_to_end('\npitar::start(*this, mutex);')

        # patch PiPedalModel::Close
        with BlockExtractor(file, 'void PiPedalModel::Close()') as close:
            close.add_to_start('pitar::close();\n')

        # patch PiPedalModel::~PiPedalModel
        with BlockExtractor(file, 'PiPedalModel::~PiPedalModel()') as destruct:
            destruct.add_to_start('pitar::close();\n')

        # patch PiPedalModel::SetPresetChanged
        # this method fires when a ControlValue changes, a PedalboardItem is enabled/disabled, etc
        with BlockExtractor(
            file, 'void PiPedalModel::SetPresetChanged(int64_t clientId, bool value, bool changeSnapshotSelect)'
        ) as spc:
            spc.prepend_code(
                'if (value != this->hasPresetChanged)',
                '\npitar::on_pedal_value_changed();',
            )

        # patch PiPedalModel::FirePedalboardChanged
        # this method forces a full reload of the current pedalboard
        # fires on LoadPreset, OpenBank, preset name changes, pedalboard split, snapshot changed, UpdateCurrentPedalboard, etc
        with BlockExtractor(
            file, 'void PiPedalModel::FirePedalboardChanged(int64_t clientId, bool loadAudioThread)'
        ) as fpbc:
            fpbc.prepend_code(
                'for (auto &subscriber : subscribers)',
                'pitar::on_pedalboard_changed();',
            )

        # patch PiPedalModel::OnUpdateStatusChanged
        with BlockExtractor(
            file, 'void PiPedalModel::OnUpdateStatusChanged(const UpdateStatus &updateStatus)'
        ) as ousc:
            ousc.prepend_code(
                'if (this->currentUpdateStatus != updateStatus)',
                'pitar::on_update_status_changed(updateStatus);\n',
            )

        # patch PiPedalModel::RequestShutdown
        with BlockExtractor(file, 'void PiPedalModel::RequestShutdown(bool restart)') as rs:
            rs.replace_code(
                'void PiPedalModel::RequestShutdown(bool restart)',
                'bool PiPedalModel::RequestShutdown(bool restart)',
            )
            rs.replace_code(
                'GetAdminClient().RequestShutdown(restart);',
                'return GetAdminClient().RequestShutdown(restart);',
            )
            rs.add_to_end('\nreturn true;')


def _patch_proj_cmakelists(test: bool, debug_flag: bool) -> None:
    """Adds the Cortex-A76 compiler flag (arm64 builds), '.Pitar' to PiPedal's DISPLAY_VERSION, and an install rule
    for Pitar's power LED udev rule"""

    with SourceFile(PIPEDAL_DIR / 'CMakeLists.txt', test, 'cmake') as file:
        # add A76 compiler flag for Raspberry Pi 5 optimizations (arm64 builds only, like Pitar's own
        # CMakeLists.txt)
        file.prepend_code(
            'set (DISPLAY_VERSION "',
            """if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    add_compile_options(-mcpu=cortex-a76)
endif()""",
        )

        # add ".Pitar" to DISPLAY_VERSION
        file.replace_code(
            r'(?<=^set \(DISPLAY_VERSION ").*(?="\)$)',
            lambda m: m.group(0) + '.Pitar',
            find_mode='re',
            re_flags=re.MULTILINE,
        )

        file.prepend_code(
            'message(STATUS "CMAKE_SYSTEM_PROCESSOR: ${CMAKE_SYSTEM_PROCESSOR}")',
            """install(
    FILES ${PROJECT_SOURCE_DIR}/src/udev/90-pitar-power-led.rules DESTINATION /usr/lib/udev/rules.d/
)
""",
        )


def _patch_src_cmakelists(test: bool, debug_flag: bool) -> None:
    """Adds Pitar's source files and lgpio to src/CMakeLists.txt"""

    with SourceFile(PIPEDAL_DIR / 'src/CMakeLists.txt', test, 'cmake') as file:
        # configure common/pitarVersion.h and create PITAR_SOURCES cmake variable
        SET_PPS = re.escape('set (PIPEDAL_SOURCES') + r'\s*$'

        if debug_flag:
            file.prepend_code(
                SET_PPS,
                'add_compile_definitions("PITAR_DEBUG")\n',
                find_mode='re',
                re_flags=re.MULTILINE,
            )

        file.prepend_code(
            SET_PPS,
            """configure_file(common/pitarVersion.h.in common/pitarVersion.h @ONLY)

set (PITAR_SOURCES
    # audio patch
    audio/pitarAudio.cpp audio/pitarAudio.h

    # common/lgpioWrapper
    common/lgpioWrapper/lgpioWrapper.h

    # common
    common/config.h common/fmt.h
    common/logging.h common/ioConfig.h common/module.h common/pitarVersion.h.in common/screens.h

    # modules/sensors
    modules/sensors/gpio.h modules/sensors/power.h

    # modules/ssd1681
    modules/ssd1681/fonts.h modules/ssd1681/fonts.cpp modules/ssd1681/ssd1681.h modules/ssd1681/ssd1681.cpp

    # modules
    modules/blink.h modules/epd.h modules/sensors.h

    pitar.h pitar.cpp
)
""",
            find_mode='re',
            re_flags=re.MULTILINE,
        )

        # add PITAR_SOURCES to PIPEDAL_SOURCES
        file.append_code(
            SET_PPS,
            '    ${PITAR_SOURCES}',
            find_mode='re',
            re_flags=re.MULTILINE,
        )

        # link lgpio to pipedal
        TID_LPPD = 'target_include_directories(libpipedald PUBLIC ${PIPEDAL_INCLUDES}'
        file.prepend_code(
            TID_LPPD,
            """find_library(LGPIO_LIB
    NAMES lgpio
    PATHS /usr/local/lib
    NO_DEFAULT_PATH)
find_path(LGPIO_INCLUDE_DIR
    NAMES lgpio.h
    PATHS /usr/local/include
    NO_DEFAULT_PATH)

if(NOT LGPIO_LIB OR NOT LGPIO_INCLUDE_DIR)
    message(FATAL_ERROR "lgpio not found in /usr/local - build it from source first")
endif()
message(STATUS "Using lgpio: ${LGPIO_LIB}")
""",
        )
        file.replace_code(TID_LPPD, TID_LPPD + ' ${LGPIO_INCLUDE_DIR}')
        file.append_code(
            re.escape('target_link_libraries(libpipedald') + r'[^)]*?PRIVATE\s*$',
            '    ${LGPIO_LIB}',
            find_mode='re',
            re_flags=re.MULTILINE | re.DOTALL,
        )

        # add pitarAudio patch to pipedal_latency_test
        file.append_code(
            re.escape('add_executable(pipedal_latency_test') + r'\s*$',
            '    audio/pitarAudio.cpp audio/pitarAudio.h',
            find_mode='re',
            re_flags=re.MULTILINE,
        )


def _etc_pitar_setup(cmd_prefix: str = '') -> str:
    """Shell code that creates Pitar's config directory, /etc/pitar, and an empty config.txt in it. An
    existing config.txt is kept. Both are owned by the pitar user, so the config can be edited without sudo.
    cmd_prefix goes before each command that needs root (install.sh puts sudo before its commands)."""

    return f"""# Pitar's config directory, with an empty config file (an existing config.txt is kept)
{cmd_prefix}install -d -m 0755 -o pitar -g pitar /etc/pitar || echo "Warning: failed to create /etc/pitar"
if [ -d /etc/pitar ] && [ ! -e /etc/pitar/config.txt ]; then
    {cmd_prefix}install -m 0644 -o pitar -g pitar /dev/null /etc/pitar/config.txt \\
        || echo "Warning: failed to create /etc/pitar/config.txt"
fi"""


def _udev_pitar_led_setup(cmd_prefix: str = '') -> str:
    """Shell code that gives pipedald write access to the Pi's power LED. It creates the pitar-led group,
    adds pipedal_d to it, applies the udev rule (90-pitar-power-led.rules) that gives that group write
    access to the LED's sysfs files, and restarts pipedald if pipedal_d was just added to the group, since a
    running process doesn't get new groups. A failed step prints a warning and the rest still run, so the
    install never fails because of the power LED. cmd_prefix goes before each command that needs root
    (install.sh puts sudo before its commands)."""

    return f"""# Write access to the power LED for pipedald, through the pitar-led group and Pitar's udev rule
pitar_restart_pipedald=0
if ! getent group pitar-led >/dev/null; then
    {cmd_prefix}groupadd --system pitar-led \\
        || echo "Warning: failed to create group pitar-led. Pitar won't be able to control the power LED"
fi
if getent group pitar-led >/dev/null && ! id -nG pipedal_d 2>/dev/null | grep -qw pitar-led; then
    if {cmd_prefix}usermod -aG pitar-led pipedal_d; then
        pitar_restart_pipedald=1
    else
        echo "Warning: failed to add pipedal_d to group pitar-led. Pitar won't be able to control the power LED"
    fi
fi
{cmd_prefix}udevadm control --reload-rules \\
    && {cmd_prefix}udevadm trigger --action=change --subsystem-match=leds --sysname-match=PWR \\
    || echo "Warning: failed to apply Pitar's power LED udev rule. Reboot to apply it"
if [ "$pitar_restart_pipedald" = 1 ]; then
    {cmd_prefix}systemctl try-restart pipedald.service \\
        || echo "Warning: failed to restart pipedald. Reboot to let Pitar control the power LED"
fi"""


def _patch_postinst(test: bool, debug_flag: bool) -> None:
    """Makes the .deb's postinst, after pipedalconfig --install, create /etc/pitar with an empty config.txt
    and give pipedald write access to the power LED. Failures only print warnings, so the package still
    installs."""

    commands = f'{_etc_pitar_setup()}\n{_udev_pitar_led_setup()}'

    with SourceFile(PIPEDAL_DIR / 'debian/postinst', test, 'shell') as file:
        file.append_code('/usr/bin/pipedalconfig --install', commands)


def _patch_install_sh(test: bool, debug_flag: bool) -> None:
    """Makes install.sh, after pipedalconfig --install, create /etc/pitar with an empty config.txt and give
    pipedald write access to the power LED. Failures only print warnings, and the rest of install.sh still
    runs."""

    commands = f'{_etc_pitar_setup("sudo ")}\n{_udev_pitar_led_setup("sudo ")}'

    with SourceFile(PIPEDAL_DIR / 'install.sh', test, 'shell') as file:
        file.append_code('sudo /usr/bin/pipedalconfig --install', commands)


def _patch_curl_cpp(test: bool, debug_flag: bool) -> None:
    """Patch exit and execv calls that could cause PiPedal to hang indefinitely after forking"""

    with SourceFile(PIPEDAL_DIR / 'src/Curl.cpp', test, 'cpp') as file:
        fn_header = 'static int curlExec'
        file.assert_contains_count(fn_header, count=1)

        with BlockExtractor(file, fn_header) as ce:
            ce.replace_code('exit(EXIT_FAILURE);', '_exit(EXIT_FAILURE);', count=3)


def _patch_sysexec_cpp(test: bool, debug_flag: bool) -> None:
    """Patch exit call that could cause PiPedal to hang indefinitely after forking"""

    with SourceFile(PIPEDAL_DIR / 'PiPedalCommon/src/SysExec.cpp', test, 'cpp') as file:
        with BlockExtractor(file, 'int pipedal::sysExec(const char *szCommand)') as se:
            se.replace_code(
                'exit(-1);',
                '_exit(-1);',
            )


OPTIONAL: tuple[PatchFunction, ...] = ()
MANDATORY: tuple[PatchFunction, ...] = (
    _patch_alsadriver,
    _patch_pipedalmodel_hpp,
    _patch_pipedalmodel_cpp,
    _patch_proj_cmakelists,
    _patch_src_cmakelists,
    _patch_postinst,
    _patch_install_sh,
    _patch_curl_cpp,
    _patch_sysexec_cpp,
)


def patch_pipedal(*args) -> None:
    def parse_dir(arg_name: str, dir_str: str) -> Path:
        dir_path = Path(dir_str).expanduser()
        if not dir_path.exists():
            raise ArgumentError(f'{arg_name} "{dir_path}" does not exist')
        if not dir_path.is_dir():
            raise ArgumentError(f'{arg_name} "{dir_path}" is not a dir')
        return dir_path

    # parse args
    parsed_args = [str(arg) for arg in args]

    def extract_flag(flag: str) -> bool:
        if flag in parsed_args:
            parsed_args.remove(flag)
            return True
        return False

    # extract flags from args
    DRY_RUN = extract_flag('-dry')
    PITAR_DEBUG = extract_flag('-pitar-debug')

    if len(parsed_args) == 2:
        global PITAR_DIR, PIPEDAL_DIR
        PITAR_DIR = parse_dir('pitar-dir', parsed_args[0])
        PIPEDAL_DIR = parse_dir('pipedal-dir', parsed_args[1])
    elif parsed_args:
        # unprocessed args exist
        raise ArgumentError(f'Invalid argument count ({len(parsed_args)}). Args are {pretty_list(parsed_args)}')

    try:
        PIPEDAL_VERSION = read_cmake_project_version(PIPEDAL_DIR / 'CMakeLists.txt')
    except Exception as e:
        print(f"Failed to extract PiPedal's cmake project version from {PIPEDAL_DIR / 'CMakeLists.txt'} ({e})")
        sys.exit(1)

    try:
        PITAR_VERSION = load_version_from_cpp('PITAR_VERSION', PITAR_DIR / 'src/common/pitarVersion.h.in')
        PITAR_TESTED_AGAINST = read_version_from_cpp(
            'PITAR_TESTED_AGAINST', PITAR_DIR / 'src/common/pitarVersion.h.in'
        )
    except (PatchAbort, OSError) as e:
        print(f"Failed to read Pitar's versions from {PITAR_DIR / 'src/common/pitarVersion.h.in'} ({e})")
        sys.exit(1)

    print(f'{PIPEDAL_DIR = }')
    print(f'{PIPEDAL_VERSION = }')
    print(f'{PITAR_TESTED_AGAINST = }')
    print(f'{PITAR_DIR = }')
    print(f'{PITAR_VERSION = }')
    print(f'{PITAR_DEBUG = }')
    print(f'{DRY_RUN = }\n')

    if PIPEDAL_VERSION != PITAR_TESTED_AGAINST:
        print('=' * 80)
        print(
            'WARNING: This version of Pitar has not been tested against the detected PiPedal source version. Patching may succeed, but there is no guarantee that Pitar will actually work correctly.'
        )
        print('=' * 80)
        print()
        if not DRY_RUN:
            try:
                answer = input('Continue anyway? [y/N]: ')
            except EOFError:  # no terminal to ask (stdin closed or redirected)
                answer = ''
            if answer.lower().strip() != 'y':
                sys.exit(1)

    print('Checking PiPedal source file patchability:')

    try_patches('Optional', OPTIONAL, is_test=True, debug_flag=PITAR_DEBUG)
    if not try_patches('Mandatory', MANDATORY, is_test=True, debug_flag=PITAR_DEBUG):
        print(
            f"""\nOne or more mandatory Pitar patches would not succeed. No new patches were applied.

Restore your PiPedal dir to a known good state:
cd {PIPEDAL_DIR}
git restore .
git clean -fd -- src/
git checkout v{PITAR_TESTED_AGAINST}
git submodule update --init --recursive
./react-config

And then try patching again.
"""
        )
        sys.exit(1)

    if DRY_RUN:
        print('\nAll patches would be successful')
    else:
        print('\nCopying Pitar source files into PiPedal src dir:')

        COPY_TO_SRC: tuple[Path, ...] = tuple(
            PITAR_DIR / 'src' / src
            for src in [
                'pitar.cpp',
                'pitar.h',
                'audio',
                'common',
                'modules',
                'udev',
            ]
        )
        copy_files_and_folders(COPY_TO_SRC, PIPEDAL_DIR / 'src')

        print("\nApplying Pitar's patches to PiPedal's source files:")
        try_patches('Optional', OPTIONAL, is_test=False, debug_flag=PITAR_DEBUG)
        if not try_patches('Mandatory', MANDATORY, is_test=False, debug_flag=PITAR_DEBUG):
            print('\nOne or more patches failed to apply.')
            sys.exit(1)

        print('\nAll patches were successful.')

    sys.exit(0)
