import re
import sys
from pathlib import Path

from .common import ArgumentError, PatchFunction
from .lib import (
    BlockExtractor,
    SourceFile,
    copy_files_and_folders,
    load_version_from_cpp,
    read_cmake_project_version,
    read_version_from_cpp,
    try_patches,
)

PITAR_SRC_DIR = Path('~/pitar-v2/src').expanduser()
PIPEDAL_DIR = Path('~/pipedal').expanduser()


def _patch_alsadriver(is_test: bool) -> None:
    """Adds required header and adds differential audio processing"""

    with SourceFile(PIPEDAL_DIR / 'src/AlsaDriver.cpp', is_test, 'cpp') as file:
        file.prepend_code(
            'using namespace pipedal;',
            '#include "audio/pitarAudio.h"\n',
        )

        with BlockExtractor(file, 'PIPEDAL_NON_INLINE void AudioThread()') as at:
            at.append_code(
                '(this->*copyInputFn)(framesRead);',
                'pitar::audio::apply_differential_audio(this->deviceCaptureBuffers, framesRead);',
            )


def _patch_pipedalmodel_hpp(is_test: bool) -> None:
    with SourceFile(PIPEDAL_DIR / 'src/PiPedalModel.hpp', is_test, 'cpp') as file:
        file.replace_code(
            'void RequestShutdown(bool restart);',
            'bool RequestShutdown(bool restart);',
        )


def _patch_pipedalmodel_cpp(is_test: bool) -> None:
    """Adds required header, reconfigures RPi's governor, and adds Pitar hook to PiPedalModel::LoadPreset"""

    with SourceFile(PIPEDAL_DIR / 'src/PiPedalModel.cpp', is_test, 'cpp') as file:
        file.prepend_code(
            'using namespace pipedal;',
            '#include "pitar.h"\n',
        )

        # patch PiPedalModel::Load
        with BlockExtractor(file, 'void PiPedalModel::Load()') as load:
            # inject pitar::start hook
            load.append_code(
                'RestartAudio();',
                'pitar::start(*this, mutex);',
            )

        # patch PiPedalModel::Close
        with BlockExtractor(file, 'void PiPedalModel::Close()') as close:
            close.prepend_code(
                'std::unique_ptr<AudioHost> oldAudioHost;',
                'pitar::close();\n',
            )

        # patch PiPedalModel::~PiPedalModel
        with BlockExtractor(file, 'PiPedalModel::~PiPedalModel()') as destruct:
            destruct.prepend_code(
                'CancelNetworkChangingTimer();',
                'pitar::close();\n',
            )

        # patch PiPedalModel::SetPresetChanged
        # this method fires when a ControlValue changes, a PedalboardItem is enabled/disabled, etc
        with BlockExtractor(
            file, 'void PiPedalModel::SetPresetChanged(int64_t clientId, bool value, bool changeSnapshotSelect)'
        ) as spc:
            spc.prepend_code(
                'if (value != this->hasPresetChanged)',
                '\npitar::on_pedalboard_changed(false);\n',
            )

        # patch PiPedalModel::FirePedalboardChanged
        # this method forces a full reload of the current pedalboard
        # fires on LoadPreset, OpenBank, preset name changes, pedalboard split, snapshot changed, UpdateCurrentPedalboard, etc
        with BlockExtractor(
            file, 'void PiPedalModel::FirePedalboardChanged(int64_t clientId, bool loadAudioThread)'
        ) as fpc:
            fpc.append_code(
                re.escape('subscriber->OnPedalboardChanged(clientId, this->pedalboard);') + r'\s*}',
                'pitar::on_pedalboard_changed(true);',
                find_mode='re',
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
            rs.prepend_code(
                r'}\Z',  # last curly brace in the function definition
                '\nreturn true;',
                indent=4,
                find_mode='re',
                re_flags=0,
            )


def _patch_proj_cmakelists(test: bool) -> None:
    """Adds the Cortex-A76 compiler flag (arm64 builds) and '.Pitar' to PiPedal's DISPLAY_VERSION"""

    with SourceFile(PIPEDAL_DIR / 'CMakeLists.txt', test, 'cmake') as file:
        # add A76 compiler flag for Raspberry Pi 5 optimizations (arm64 builds only, like Pitar's own
        # src/CMakeLists.txt)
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


def _patch_src_cmakelists(test: bool) -> None:
    """Adds Pitar's required libraries and source files to src/CMakeLists.txt"""

    with SourceFile(PIPEDAL_DIR / 'src/CMakeLists.txt', test, 'cmake') as file:
        # configure common/pitarVersion.h and create PITAR_SOURCES cmake variable
        SET_PPS = re.escape('set (PIPEDAL_SOURCES') + r'\s*$'
        file.prepend_code(
            SET_PPS,
            """install(
    FILES pitar.tmpfiles.conf
    DESTINATION /usr/lib/tmpfiles.d
    RENAME pitar.conf
)

configure_file(common/pitarVersion.h.in common/pitarVersion.h @ONLY)

set (PITAR_SOURCES
    audio/pitarAudio.cpp audio/pitarAudio.h
    blink/pitarBlink.cpp blink/pitarBlink.h
    common/pitarModule.h
    common/lgpio_wrapper.cpp common/lgpio_wrapper.h common/pitarIOConfig.h common/pitarLog.cpp common/pitarLog.h
    common/pitarTimerManager.cpp common/pitarTimerManager.h common/pitarVersion.h.in common/timer.cpp common/timer.h
    epd/pitarEPD.cpp epd/pitarEPD.h epd/pitarScreens.h
    epd/ssd1681/ssd1681.cpp epd/ssd1681/ssd1681.h epd/ssd1681/fonts.cpp epd/ssd1681/fonts.h
    gpio/pitarGPIO.cpp gpio/pitarGPIO.h
    config/pitarConfig.cpp config/pitarConfig.h
    power/pitarPower.cpp power/pitarPower.h
    worker/pitarWorker.cpp worker/pitarWorker.h
    pitar.cpp pitar.h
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

        # add Pitar patches to pipedaladmind
        file.append_code(
            re.escape('target_link_libraries(pipedaladmind ') + r'[^\n]*$',
            'target_include_directories(pipedaladmind PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})',
            find_mode='re',
            re_flags=re.MULTILINE,
        )
        file.append_code(
            'add_executable(pipedaladmind AdminMain.cpp CommandLineParser.hpp',
            """    common/pitarLog.cpp common/pitarLog.h common/pitarTimerManager.cpp common/pitarTimerManager.h
    common/timer.cpp common/timer.h blink/pitarBlinkIO.cpp blink/pitarBlinkIO.h""",
        )


def _patch_curl_cpp(test: bool) -> None:
    """Patch exit and execv calls that could cause PiPedal to hang indefinitely after forking"""

    with SourceFile(PIPEDAL_DIR / 'src/Curl.cpp', test, 'cpp') as file:
        fn_header = 'static int curlExec'
        file.assert_contains_count(fn_header, count=1)

        with BlockExtractor(file, fn_header) as ce:
            ce.replace_code('exit(EXIT_FAILURE);', '_exit(EXIT_FAILURE);', count=3)


def _patch_sysexec_cpp(test: bool) -> None:
    """Patch exit call that could cause PiPedal to hang indefinitely after forking"""

    with SourceFile(PIPEDAL_DIR / 'PiPedalCommon/src/SysExec.cpp', test, 'cpp') as file:
        with BlockExtractor(file, 'int pipedal::sysExec(const char *szCommand)') as se:
            se.replace_code(
                'exit(-1);',
                '_exit(-1);',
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
    args = [str(arg) for arg in args]

    # extract the -dry flag from args
    dry_run: bool = False
    if '-dry' in args:
        dry_run = True
        args = [arg for arg in args if arg != '-dry']

    global PITAR_SRC_DIR, PIPEDAL_DIR
    if not args:
        # use default dir paths
        PITAR_SRC_DIR = Path('~/pitar-v2/src').expanduser()
        PIPEDAL_DIR = Path('~/pipedal').expanduser()
    elif len(args) == 2:
        PITAR_SRC_DIR = parse_dir('pitar-src-dir', args[0])
        PIPEDAL_DIR = parse_dir('pipedal-dir', args[1])
    else:
        raise ArgumentError('Invalid argument count')

    try:
        PIPEDAL_VERSION = read_cmake_project_version(PIPEDAL_DIR / 'CMakeLists.txt')
    except Exception as e:
        print(f"Failed to extract PiPedal's cmake project version from {PIPEDAL_DIR / 'CMakeLists.txt'} ({e})")
        sys.exit(1)

    PITAR_VERSION = load_version_from_cpp('PITAR_VERSION', PITAR_SRC_DIR / 'common/pitarVersion.h.in')
    PITAR_TESTED_AGAINST = read_version_from_cpp('PITAR_TESTED_AGAINST', PITAR_SRC_DIR / 'common/pitarVersion.h.in')

    print(f'{PIPEDAL_DIR = }')
    print(f'{PIPEDAL_VERSION = }')
    print(f'{PITAR_TESTED_AGAINST = }')
    print(f'{PITAR_SRC_DIR = }')
    print(f'{PITAR_VERSION = }\n')

    if PIPEDAL_VERSION != PITAR_TESTED_AGAINST:
        print('=' * 80)
        print(
            'WARNING: This version of Pitar has not been tested against the detected PiPedal source version. Patching may succeed, but there is no guarantee that Pitar will actually work correctly.'
        )
        print('=' * 80)
        print()
        if not dry_run and input('Continue anyway? [y/N]: ').lower().strip() != 'y':
            sys.exit(1)

    optional: list[PatchFunction] = []
    mandatory: list[PatchFunction] = [
        _patch_alsadriver,
        _patch_pipedalmodel_hpp,
        _patch_pipedalmodel_cpp,
        _patch_proj_cmakelists,
        _patch_src_cmakelists,
        _patch_curl_cpp,
        _patch_sysexec_cpp,
    ]

    copy_to_src = [
        'pitar.cpp',
        'pitar.h',
        'pitar.tmpfiles.conf',
        'audio',
        'blink',
        'common',
        'config',
        'epd',
        'gpio',
        'power',
        'worker',
    ]
    copy_to_src = [PITAR_SRC_DIR / src for src in copy_to_src]

    print('Checking PiPedal source file patchability:')

    try_patches('Optional', optional, is_test=True)
    if not try_patches('Mandatory', mandatory, is_test=True):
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

    if dry_run:
        print('\nAll patches would be successful')
    else:
        print('\nCopying Pitar source files into PiPedal src dir:')
        copy_files_and_folders(copy_to_src, PIPEDAL_DIR / 'src')

        print("\nApplying Pitar's patches to PiPedal's source files:")
        try_patches('Optional', optional, is_test=False)
        if not try_patches('Mandatory', mandatory, is_test=False):
            print('\nOne or more patches failed to apply.')
            sys.exit(1)

        print('\nAll patches were successful.')

    sys.exit(0)
