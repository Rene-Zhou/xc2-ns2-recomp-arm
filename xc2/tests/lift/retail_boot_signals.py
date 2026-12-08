# SPDX-License-Identifier: GPL-3.0-or-later
"""Send a real terminal interrupt or process signal to the synthetic retail boot."""
import fcntl
import os
from pathlib import Path
import pty
import signal
import subprocess
import sys
import tempfile
import termios


def run(executable, case):
    window = case != "headless"
    if window and sys.platform.startswith("linux") and not (os.getenv("DISPLAY") or os.getenv("WAYLAND_DISPLAY")):
        print("No window server for the windowed signal test")
        return 77
    terminal = case == "ctrl_c"
    master, slave = pty.openpty() if terminal else (None, None)
    if terminal:
        attrs = termios.tcgetattr(slave)
        attrs[3] = (attrs[3] | termios.ISIG) & ~termios.ECHO
        attrs[6][termios.VINTR] = b"\x03"
        termios.tcsetattr(slave, termios.TCSANOW, attrs)
    signum = signal.SIGTERM if case in ("sigterm", "ignored") else signal.SIGINT

    def prepare_child():
        signal.signal(signal.SIGINT, signal.SIG_IGN if case == "ignored" else signal.SIG_DFL)
        signal.signal(signal.SIGTERM, signal.SIG_DFL)
        signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGINT, signal.SIGTERM})
        if case == "blocked":
            signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT})
        if terminal:
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)

    try:
        with tempfile.TemporaryDirectory() as work:
            env = {k: v for k, v in os.environ.items() if not k.startswith(("NXRT_", "XC2_"))}
            env.update(NXRT_GFX_HIDDEN="1", SDL_AUDIO_DRIVER="dummy")
            if case == "sigterm":
                trace = Path(work, "quit.trace")
                env.update(NXRT_PROF_TRACE=str(trace), NXRT_PROF_TRACE_EVENTS="1024")
            if case != "sigint":
                env.update(NXRT_GFX_WINDOW_WIDTH="640", NXRT_GFX_WINDOW_HEIGHT="360")
            if case == "blocked":
                env["SDL_NO_SIGNAL_HANDLERS"] = "1"
            with subprocess.Popen(
                [executable, "signal-" + case], cwd=work, env=env,
                stdin=slave if terminal else subprocess.DEVNULL, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, text=True, start_new_session=terminal, preexec_fn=prepare_child,
            ) as child:
                if terminal:
                    os.close(slave)
                    slave = None
                output = []
                sent = False
                for line in child.stdout:
                    output.append(line)
                    if line.strip() == "signal fixture ready":
                        if terminal:
                            os.write(master, b"\x03")
                        else:
                            os.kill(child.pid, signum)
                        sent = True
                status = child.wait()
            if case == "sigterm" and sent:
                if not trace.is_file() or "signal-fixture" not in trace.read_text():
                    print("Window exit did not flush the final frame trace")
                    return 1
        log = "".join(output)
        expected_exit = status == 0 and "play: ending the process (pass): exit requested" in log
        if sent and (expected_exit if window else status == -signal.SIGINT):
            if case == "sigint":
                sys.stdout.writelines(line for line in output if "platform: window " in line)
            return 0
        print(log, end="")
        if window and not sent and any(s in log for s in ("no Vulkan physical device", "VK_ERROR_INCOMPATIBLE_DRIVER",
                                                          "no Vulkan loader found")):
            return 77
        print(f"{case} exit status {status}")
        return 1
    finally:
        if terminal:
            os.close(master)
            if slave is not None:
                os.close(slave)


if __name__ == "__main__":
    sys.exit(run(*sys.argv[1:]))
