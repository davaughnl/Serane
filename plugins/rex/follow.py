"""What runs in a process's pane: shows its log as it grows, and how the process ended.
argv: the log, the process ID of the server that opened the pane, and a title. Leaves when the log or that server is gone,
even if it crashed, or when the user types q."""
import os, select, sys, termios, time

sys.dont_write_bytecode = True  # a project's plugin has to be approved again when a file in it changes
from server import printable

SHOWN = 256 << 10  # bytes of a log that is long already
KEPT = 16 << 20    # pikachu keeps no more than this in a log


def say(text): print(f"\x1b[2m{printable(text)}\x1b[0m", flush=True)


def alive(pid):
    try: os.kill(pid, 0)
    except ProcessLookupError: return False
    except PermissionError: pass
    return True


def quit_typed():
    """Waits a moment for a key."""
    if not select.select([0], [], [], 0.1)[0]: return False
    key = os.read(0, 1)
    if not key: time.sleep(0.1)  # there is no keyboard
    return key in (b"q", b"\x04")


def follow(path, owner, title):
    log = open(path, "rb")
    say(f"{title} · q closes this pane, not the process")
    if os.fstat(log.fileno()).st_size > SHOWN:
        log.seek(-SHOWN, os.SEEK_END)
        log.readline()
        say(f"… the end of a longer log: {path}")
    rest, ended, full = b"", False, False
    while True:
        # Looked at before reading, so all that was written by then is shown before how it ended.
        how = ""
        if not ended:
            try:
                with open(path + ".end", encoding="utf-8") as f: how = f.read()
            except FileNotFoundError: pass
        while data := log.read(64 << 10):
            lines, newline, rest = (rest + data).rpartition(b"\n")
            sys.stdout.write(printable((lines + newline).decode(errors="replace")))
        sys.stdout.flush()
        if how:
            if rest: print(printable(rest.decode(errors="replace")))
            rest, ended = b"", True
            say(f"[{how}]")
        now = os.fstat(log.fileno())
        if now.st_nlink == 0 or not alive(owner): return
        if now.st_size >= KEPT and not ended and not full:
            say("[pikachu keeps the first 16 MB of a process's output; it goes on, but isn't shown here]")
            full = True
        if quit_typed(): return


def main():
    try: before = termios.tcgetattr(0)
    except termios.error: before = None
    try:
        if before:
            keys = termios.tcgetattr(0)
            keys[3] &= ~(termios.ICANON | termios.ECHO)
            termios.tcsetattr(0, termios.TCSANOW, keys)
        follow(sys.argv[1], int(sys.argv[2]), sys.argv[3])
    except KeyboardInterrupt:
        pass
    finally:
        if before: termios.tcsetattr(0, termios.TCSANOW, before)


if __name__ == "__main__":
    main()
