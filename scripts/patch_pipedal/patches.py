import re
import sys
from pathlib import Path

from . import lib
from .common import ArgumentError, CodeNotFound, PatchFunction, PatchMismatch, PatchNotNeeded
from .lib import (
    BlockExtractor,
    SourceFile,
    copy_files_and_folders,
    load_version_from_cpp,
    read_cmake_project_version,
    read_version_from_cpp,
    try_patches,
)

PITAR_SRC_DIR = Path('~/pitar/src').expanduser()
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


def _patch_unixsocket_hpp(is_test: bool) -> None:
    """Adds a send/receive timeout to UnixSocket::Connect, and the helpers AdminClient needs to wait
    for a reply without hanging (GetHandle, IsPeerAlive)"""

    with SourceFile(PIPEDAL_DIR / 'src/UnixSocket.hpp', is_test, 'cpp') as file:
        file.prepend_code(
            '#include <string>',
            '#include <chrono>',
        )

        file.replace_code(
            'void Connect(const std::string&remoteSocketName, const std::string &groupPermission = "");',
            r"""// timeout: applied to send() and recv() on this socket (SO_SNDTIMEO/SO_RCVTIMEO); zero = none
void Connect(const std::string&remoteSocketName, const std::string &groupPermission = "", std::chrono::milliseconds timeout = std::chrono::milliseconds::zero());""",
        )

        file.append_code(
            'void Close();',
            r"""
// The socket's file descriptor (-1 when not open), for poll()
int GetHandle() const;
 
// For a connected socket: true while a process is still bound to the remote socket
bool IsPeerAlive() const;""",
        )


def _patch_unixsocket_cpp(is_test: bool) -> None:
    """Adds a send/receive timeout to UnixSocket::Connect; Close() marks the socket closed; adds
    GetHandle and IsPeerAlive"""

    with SourceFile(PIPEDAL_DIR / 'src/UnixSocket.cpp', is_test, 'cpp') as file:
        file.append_code(
            'bool UnixSocket::IsOpen() const { return data->socket != -1; }',
            r"""
int UnixSocket::GetHandle() const { return data->socket; }
 
bool UnixSocket::IsPeerAlive() const
{
    // connect() on a fresh datagram socket fails (ECONNREFUSED, or ENOENT once the file is gone)
    // when no process is bound to the remote socket any more
    int probe = socket(PF_UNIX, SOCK_DGRAM, 0);
    if (probe == -1)
        return true; // can't tell - assume it's alive
    int rc = connect(probe, (const sockaddr *)&data->remoteAddress, sizeof(data->remoteAddress));
    close(probe);
    return rc == 0;
}""",
        )

        with BlockExtractor(file, 'void UnixSocket::Close()') as cl:
            cl.append_code(
                'unlink(data->localAddress.sun_path);',
                'data->socket = -1; // so IsOpen() is false and the fd is never closed twice',
            )

        with BlockExtractor(
            file, 'void UnixSocket::Connect(const std::string &remoteSocketName, const std::string &permissionGroup)'
        ) as conn:
            conn.replace_code(
                'void UnixSocket::Connect(const std::string &remoteSocketName, const std::string &permissionGroup)',
                'void UnixSocket::Connect(const std::string &remoteSocketName, const std::string &permissionGroup, std::chrono::milliseconds timeout)',
            )

            conn.prepend_code(
                'int e = bind(s, (sockaddr *)&data->localAddress, sizeof(data->localAddress));',
                r"""if (timeout != std::chrono::milliseconds::zero())
{
    struct timeval tv;
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    tv.tv_sec = static_cast<time_t>(secs.count());
    tv.tv_usec = static_cast<suseconds_t>(std::chrono::duration_cast<std::chrono::microseconds>(timeout - secs).count());
    if (setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0 ||
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
    {
        throw UnixSocketException("Failed to configure socket timeout", errno);
    }
}
""",
            )


def _patch_adminclient_hpp(is_test: bool) -> None:
    """Adds AdminClient::power_led_control, so Pitar can ask pipedaladmind to configure the Pi's power
    LED, and a WriteMessage overload with a per-call reply deadline"""

    with SourceFile(PIPEDAL_DIR / 'src/AdminClient.hpp', is_test, 'cpp') as file:
        file.prepend_code(
            '#include <string>',
            '#include <chrono>\n#include <string_view>',
        )

        file.append_code(
            'bool WriteMessage(const char*message);',
            'bool WriteMessage(const char*message, std::chrono::milliseconds reply_timeout);',
        )

        file.prepend_code(
            'void InstallUpdate(const std::string&filename);',
            'bool power_led_control(std::string_view speed_name);',
        )


def _patch_adminclient_cpp(is_test: bool) -> None:
    """AdminClient::WriteMessage: limits each send to the shorter of ADMIN_SEND_TIMEOUT and the
    request's reply deadline, waits for each reply with a deadline, gives up early if pipedaladmind
    dies, and closes the socket after any failure (so a late reply can't be read as the answer to a
    later request). Adds AdminClient::power_led_control."""

    with SourceFile(PIPEDAL_DIR / 'src/AdminClient.cpp', is_test, 'cpp') as file:
        file.append_code(
            '#include "CpuGovernor.hpp"',
            """#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#include <sys/time.h>""",
        )

        file.append_code(
            'const char ADMIN_SOCKET_NAME[] = "/run/pipedal/pipedal_admin";',
            r"""
// Pitar: limits on how long an admin request may take. A send only waits when pipedaladmind's
// queue is full; the reply deadline covers a handler that hangs. A request's send never waits
// longer than its reply deadline.
static constexpr auto ADMIN_SEND_TIMEOUT = std::chrono::seconds(5);
static constexpr auto ADMIN_REPLY_TIMEOUT = std::chrono::seconds(20);
// The power LED is cosmetic: short deadlines keep a stuck pipedaladmind from holding up
// pitar::close() (and PiPedal's shutdown) for the full ADMIN_SEND_TIMEOUT + ADMIN_REPLY_TIMEOUT
static constexpr auto ADMIN_LED_REPLY_TIMEOUT = std::chrono::seconds(2);

// Logs the failure and closes the socket, so the next request reconnects on a fresh socket and a
// late reply to this one is never read as the answer to a later request.
static bool admin_request_failed(UnixSocket &socket, const std::string &why)
{
    Lv2Log::error(SS("PiPedal Admin service request failed (" << why << ")"));
    socket.Close();
    return false;
}

// Sets how long the next send may wait for room in pipedaladmind's queue. Set per request: the
// socket is shared, and the LED request needs a shorter limit than PiPedal's own requests.
static bool admin_set_send_timeout(UnixSocket &socket, std::chrono::milliseconds timeout, std::string *why)
{
    using namespace std::chrono;
    const auto secs = duration_cast<seconds>(timeout);
    timeval tv{};
    tv.tv_sec = static_cast<time_t>(secs.count());
    tv.tv_usec = static_cast<suseconds_t>(duration_cast<microseconds>(timeout - secs).count());
    if (setsockopt(socket.GetHandle(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0)
    {
        *why = strerror(errno);
        return false;
    }
    return true;
}

// Waits up to reply_timeout for pipedaladmind's reply. Returns true once one is ready; false at the
// deadline, or as soon as pipedaladmind has gone (a blocked datagram recv() isn't woken when the
// sender dies).
static bool admin_wait_for_reply(UnixSocket &socket, std::chrono::milliseconds reply_timeout, std::string *why)
{
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + reply_timeout;
    for (;;)
    {
        const auto left = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
        if (left <= 0)
        {
            *why = "timed out waiting for a reply";
            return false;
        }
        pollfd pfd{socket.GetHandle(), POLLIN, 0};
        const int rc = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(left, 1000)));
        if (rc > 0)
            return true;
        if (rc < 0)
        {
            if (errno == EINTR)
                continue;
            *why = strerror(errno);
            return false;
        }
        if (!socket.IsPeerAlive())
        {
            *why = "the service stopped before replying";
            return false;
        }
    }
}""",
        )

        with BlockExtractor(file, 'bool AdminClient::WriteMessage(const char *message)') as wm:
            wm.replace_code(
                'bool AdminClient::WriteMessage(const char *message)',
                'bool AdminClient::WriteMessage(const char *message, std::chrono::milliseconds reply_timeout)',
            )

            wm.replace_code(
                'socket.Connect(ADMIN_SOCKET_NAME, "pipedal_d");',
                'socket.Connect(ADMIN_SOCKET_NAME, "pipedal_d", ADMIN_SEND_TIMEOUT);',
            )

            wm.replace_code(
                'socket.Send(message, strlen(message));',
                r"""if (std::string why; !admin_set_send_timeout(socket, std::min<std::chrono::milliseconds>(ADMIN_SEND_TIMEOUT, reply_timeout), &why))
    return admin_request_failed(socket, why);

try
{
    socket.Send(message, strlen(message));
}
catch (const std::exception &e)
{
    return admin_request_failed(socket, e.what());
}
 
if (std::string why; !admin_wait_for_reply(socket, reply_timeout, &why))
    return admin_request_failed(socket, why);""",
            )

            wm.replace_code(
                'socket.Receive(responseBuffer, sizeof(responseBuffer));',
                r"""try
{
    size_t length = socket.Receive(responseBuffer, sizeof(responseBuffer) - 1);
    responseBuffer[length] = '\0';
}
catch (const std::exception &e)
{
    return admin_request_failed(socket, e.what());
}""",
            )

        file.prepend_code(
            'bool AdminClient::WriteMessage(const char *message, std::chrono::milliseconds reply_timeout)',
            r"""bool AdminClient::WriteMessage(const char *message)
{
    return WriteMessage(message, ADMIN_REPLY_TIMEOUT);
}
""",
        )

        file.prepend_code(
            'void AdminClient::InstallUpdate(const std::string&filename)',
            r"""bool AdminClient::power_led_control(std::string_view blink_speed)
{
    std::stringstream cmd;
    cmd << "power_led_blink " << blink_speed << "\n";
    return WriteMessage(cmd.str().c_str(), ADMIN_LED_REPLY_TIMEOUT);
}
""",
        )


def _patch_adminmain_cpp(is_test: bool) -> None:
    """Patches the admin service's message loop to accept Pitar's power-LED-control message, and
    AdminServer::Stop to reset the power LED"""

    with SourceFile(PIPEDAL_DIR / 'src/AdminMain.cpp', is_test, 'cpp') as file:
        file.prepend_code(
            'using namespace std;',
            '#include "blink/pitarBlinkIO.h"\n',
        )

        # patch AdminServer::HandleCommand
        with BlockExtractor(file, 'bool HandleCommand()') as hc:
            hc.prepend_code(
                'else if (command == "setJackConfiguration")',
                r"""else if (command == "power_led_blink")
{
    result = pitar::blink_io::power_led_blink_io(args);
}""",
            )

        # patch AdminServer::Stop so it resets the Pi's power LED once its service thread has stopped
        # (no admin command can turn the LED back on after that), even if the join throws.
        # power_led_blink_io is noexcept, so it's safe in the catch
        # adminmain.cpp has more than one "void Stop()" - find the correct one to patch
        found = False
        for stop_extractor in file.iter_block_extractors('void Stop()'):
            with stop_extractor as stop:
                if 'serviceThread->join();' in stop.get_text():
                    stop.replace_code(
                        'serviceThread->join();',
                        r"""try
{
    serviceThread->join();
}
catch (...)
{
    pitar::blink_io::power_led_blink_io("None");
    throw;
}
pitar::blink_io::power_led_blink_io("None");""",
                    )
                    found = True
                    break
        if not found:
            raise CodeNotFound('"serviceThread->join()" inside "void Stop(){...}"')


def _patch_pipedalmodel_hpp(is_test: bool) -> None:
    with SourceFile(PIPEDAL_DIR / 'src/PiPedalModel.hpp', is_test, 'cpp') as file:
        file.replace_code(
            'void RequestShutdown(bool restart);',
            'bool RequestShutdown(bool restart);',
        )


def _patch_control_setters(is_test: bool) -> None:
    """Add ordinary control-write notifications, including to already patched v0.9.5 hosts."""
    path = PIPEDAL_DIR / 'src/PiPedalModel.cpp'
    with SourceFile(path, is_test, 'cpp', patch=False) as file:
        marker = lib.PATCH_CPP_PAT.search(file.get_text())
        if marker and marker[1] != lib.PATCH_VER:
            raise PatchMismatch(path)
        changed = False
        for method in ('SetInputVolume', 'SetControl'):
            with BlockExtractor(file, f'void PiPedalModel::{method}(') as setter:
                if method == 'SetInputVolume':
                    call = 'pitar::ScopedControlWrite pitar_write(mutex);'
                else:
                    signature = setter.get_text().split(')', 1)[0]
                    params = signature.split('(', 1)[1].split(',')
                    if len(params) != 4:
                        raise CodeNotFound(f'Unexpected {method} signature: {signature}')
                    item = re.search(r'(\w+)\s*$', params[1])
                    symbol = re.search(r'(\w+)\s*$', params[2])
                    if item is None or symbol is None:
                        raise CodeNotFound(f'Missing {method} parameter name: {signature}')
                    call = f'pitar::ScopedControlWrite pitar_write(mutex, {item[1]}, {symbol[1]});'
                if not setter.contains(call):
                    changed = True
                    setter.append_code(r'\A[^{]*\{', call, indent=4, find_mode='re')
        if not changed:
            raise PatchNotNeeded(path)


def _patch_pipedalmodel_cpp(is_test: bool) -> None:
    """Adds required header, reconfigures RPi's governor, and adds Pitar hook to PiPedalModel::LoadPreset"""

    with SourceFile(PIPEDAL_DIR / 'src/PiPedalModel.cpp', is_test, 'cpp') as file:
        file.prepend_code(
            'using namespace pipedal;',
            '#include "pitar.h"\n',
        )

        # patch PiPedalModel::Load
        with BlockExtractor(file, 'void PiPedalModel::Load()') as load:
            # # apply governor patch
            # GOVERNOR = 'adminClient.MonitorGovernor(storage.GetGovernorSettings());'
            # load.replace_code(GOVERNOR, '// ' + GOVERNOR)
            # load.append_code(
            #     '// ' + GOVERNOR,
            #     'adminClient.MonitorGovernor("ondemand"); // PATCH: Set RPi\'s frequency governor to ondemand (~10% power savings)',
            # )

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


def _patch_postinst(test: bool) -> None:
    """Patch PiPedal's .deb postinst to immediately activate the pitar.conf systemd-tmpfile (to create /etc/pitar/ prior to installing PiPedal)"""

    with SourceFile(PIPEDAL_DIR / 'debian/postinst', test, 'shell') as file:
        file.prepend_code(
            '/usr/bin/pipedalconfig --install',
            """/usr/bin/systemd-tmpfiles --create /usr/lib/tmpfiles.d/pitar.conf || true
/usr/bin/pipedalconfig --install""",
        )


def _patch_install_sh(test: bool) -> None:
    """Patch PiPedal's install.sh script to immediately activate the pitar.conf systemd-tmpfile (to create /etc/pitar/ prior to installing PiPedal)"""

    with SourceFile(PIPEDAL_DIR / 'install.sh', test, 'shell') as file:
        file.prepend_code(
            'sudo /usr/bin/pipedalconfig --install',
            """sudo /usr/bin/systemd-tmpfiles --create /usr/lib/tmpfiles.d/pitar.conf || true
sudo /usr/bin/pipedalconfig --install""",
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
        PITAR_SRC_DIR = Path('~/pitar/src').expanduser()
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
        _patch_unixsocket_hpp,
        _patch_unixsocket_cpp,
        _patch_adminclient_hpp,
        _patch_adminclient_cpp,
        _patch_adminmain_cpp,
        _patch_pipedalmodel_hpp,
        _patch_pipedalmodel_cpp,
        _patch_control_setters,
        _patch_proj_cmakelists,
        _patch_src_cmakelists,
        _patch_curl_cpp,
        _patch_sysexec_cpp,
        _patch_postinst,
        _patch_install_sh,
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
