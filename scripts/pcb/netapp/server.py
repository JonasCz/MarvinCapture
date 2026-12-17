"""Local server for the net-tracing web app: static files from APPDIR plus /api/connections (GET/POST JSON,
stored in APPDIR/connections.json, a backup copy kept per save).

usage: python3 -I server.py APPDIR [--port 8765] [--host 0.0.0.0]   (default host 127.0.0.1)
"""
import sys, os, json, time, shutil
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler
from functools import partial


def make_handler(appdir):
    store = os.path.join(appdir, 'connections.json')

    class H(SimpleHTTPRequestHandler):
        def do_GET(self):
            if self.path.startswith('/api/connections'):
                data = open(store, 'rb').read() if os.path.exists(store) else b'null'
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(data)
                return
            return super().do_GET()

        def do_POST(self):
            if not self.path.startswith('/api/connections'):
                self.send_error(404)
                return
            n = int(self.headers.get('Content-Length', '0'))
            body = self.rfile.read(n)
            try:
                json.loads(body)
            except ValueError:
                self.send_error(400, 'bad json')
                return
            if os.path.exists(store):
                os.makedirs(os.path.join(appdir, 'backup'), exist_ok=True)
                shutil.copy(store, os.path.join(appdir, 'backup', 'connections-%d.json' % int(time.time())))
            tmp = store + '.tmp'
            open(tmp, 'wb').write(body)
            os.replace(tmp, store)
            self.send_response(204)
            self.end_headers()

        def log_message(self, *a):
            pass

    return partial(H, directory=appdir)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__); sys.exit(1)
    port = int(sys.argv[sys.argv.index('--port') + 1]) if '--port' in sys.argv else 8765
    host = sys.argv[sys.argv.index('--host') + 1] if '--host' in sys.argv else '127.0.0.1'
    srv = ThreadingHTTPServer((host, port), make_handler(os.path.abspath(sys.argv[1])))
    print('serving %s on http://%s:%d' % (sys.argv[1], host, port), flush=True)
    srv.serve_forever()
