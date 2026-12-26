"""Start a loopback mock HTTP server with cleanup owned by the caller's ExitStack."""
import http.server
import threading


class QuietHandler(http.server.BaseHTTPRequestHandler):
    """A mock server's handler that keeps requests out of the test's output."""

    def log_message(self, *args):
        pass


def serve(stack, handler):
    server = stack.enter_context(http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler))
    thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.01}, daemon=True)
    thread.start()
    stack.callback(thread.join)
    stack.callback(server.shutdown)
    return f"http://127.0.0.1:{server.server_port}"
