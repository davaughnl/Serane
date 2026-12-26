"""What runs in a process's pane: shows its log as it grows, and how the process ended.
argv: the log, the process ID of the server that opened the pane, and a title. Leaves when the log or that server is gone,
even if it crashed, or when the user types q."""
import contextlib, os, select, sys, termios, time

sys.dont_write_bytecode = True  # a project's plugin has to be approved again when a file in it changes
from server import printable

SHOWN = 256 << 10  # bytes of a log that is long already
KEPT = 16 << 20    # serane keeps no more than this in a log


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


class Log:
    """A process's log, printed line by line as it is written."""

    def __init__(self, path):
        self.path = path
        self.file = open(path, "rb")
        self.partial = b""  # the line still being written

    def stat(self): return os.fstat(self.file.fileno())

    def skip_to_end(self):
        if self.stat().st_size <= SHOWN: return
        self.file.seek(-SHOWN, os.SEEK_END)
        self.file.readline()
        say(f"… the end of a longer log: {self.path}")

    def show_new(self):
        while data := self.file.read(64 << 10):
            lines, newline, self.partial = (self.partial + data).rpartition(b"\n")
            sys.stdout.write(printable((lines + newline).decode(errors="replace")))
        sys.stdout.flush()

    def ending(self):
        """How the process ended, or "" while it hasn't."""
        with contextlib.suppress(FileNotFoundError), open(self.path + ".end", encoding="utf-8") as f:
            return f.read()
        return ""

    def show_ending(self, how):
        if self.partial: print(printable(self.partial.decode(errors="replace")))
        self.partial = b""
        say(f"[{how}]")


def follow(path, owner, title):
    log = Log(path)
    say(f"{title} · q closes this pane, not the process")
    log.skip_to_end()
    ended = full = False
    while True:
        # Looked at before reading, so all that was written by then is shown before how it ended.
        how = "" if ended else log.ending()
        log.show_new()
        if how:
            log.show_ending(how)
            ended = True
        now = log.stat()
        if now.st_nlink == 0 or not alive(owner): return
        if now.st_size >= KEPT and not (ended or full):
            say("[serane keeps the first 16 MB of a process's output; it goes on, but isn't shown here]")
            full = True
        if quit_typed(): return


@contextlib.contextmanager
def single_keys():
    """Keys arrive one at a time and aren't echoed, if there is a terminal."""
    try: before = termios.tcgetattr(0)
    except termios.error:
        yield
        return
    try:
        keys = termios.tcgetattr(0)
        keys[3] &= ~(termios.ICANON | termios.ECHO)
        termios.tcsetattr(0, termios.TCSANOW, keys)
        yield
    finally:
        termios.tcsetattr(0, termios.TCSANOW, before)


def main():
    with contextlib.suppress(KeyboardInterrupt), single_keys():
        follow(sys.argv[1], int(sys.argv[2]), sys.argv[3])


if __name__ == "__main__":
    main()
