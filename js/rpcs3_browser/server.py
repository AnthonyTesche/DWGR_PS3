#!/usr/bin/env python3
import http.server
import socketserver
import re
import argparse
from functools import partial
from pathlib import Path
from urllib.parse import urlsplit

class CORSRequestHandler(http.server.SimpleHTTPRequestHandler):
    firmware_path = None
    allowed_origins = {
        'http://localhost:3030',
        'http://localhost:3032',
        'http://127.0.0.1:3030',
        'http://127.0.0.1:3032',
    }

    def do_GET(self):
        if urlsplit(self.path).path == '/_firmware/PS3UPDAT.PUP':
            path = self.firmware_path
            if not path or not path.is_file():
                return self.send_error(404, 'PS3UPDAT.PUP is not configured')
            try:
                with path.open('rb') as file:
                    file.seek(0, 2)
                    length = file.tell()
                    file.seek(0)
                    self.send_response(200)
                    self.send_header('Content-Type', 'application/octet-stream')
                    self.send_header('Content-Length', str(length))
                    self.send_header('Cache-Control', 'no-store')
                    self.end_headers()
                    self.copyfile(file, self.wfile, length)
            except OSError:
                return self.send_error(404, 'PS3UPDAT.PUP is unavailable')
            return

        range_header = self.headers.get('Range')
        match = re.fullmatch(r'bytes=(\d+)-(\d*)', range_header or '')
        if not match:
            return super().do_GET()

        path = self.translate_path(self.path)
        try:
            file = open(path, 'rb')
        except OSError:
            return self.send_error(404, 'File not found')
        with file:
            file.seek(0, 2)
            total = file.tell()
            start = int(match.group(1))
            end = min(int(match.group(2)) if match.group(2) else total - 1, total - 1)
            if start >= total or end < start:
                self.send_response(416)
                self.send_header('Content-Range', f'bytes */{total}')
                self.end_headers()
                return
            length = end - start + 1
            file.seek(start)
            self.send_response(206)
            self.send_header('Content-Type', self.guess_type(path))
            self.send_header('Content-Length', str(length))
            self.send_header('Content-Range', f'bytes {start}-{end}/{total}')
            self.send_header('Accept-Ranges', 'bytes')
            self.end_headers()
            self.copyfile(file, self.wfile, length)

    def copyfile(self, source, outputfile, length=None):
        if length is None:
            return super().copyfile(source, outputfile)
        remaining = length
        while remaining:
            data = source.read(min(64 * 1024, remaining))
            if not data:
                break
            outputfile.write(data)
            remaining -= len(data)

    def end_headers(self):
        # COOP/COEP are required for SharedArrayBuffer, which the WASM build
        # needs for PPU/SPU JIT worker threads.
        self.send_header('Cross-Origin-Opener-Policy', 'same-origin')
        self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
        self.send_header('Cross-Origin-Resource-Policy', 'cross-origin')
        origin = self.headers.get('Origin')
        if origin in self.allowed_origins:
            self.send_header('Access-Control-Allow-Origin', origin)
            self.send_header('Vary', 'Origin')
            self.send_header('Access-Control-Allow-Methods', 'GET, OPTIONS')
            self.send_header('Access-Control-Allow-Headers', 'Range, Content-Type')
            self.send_header('Access-Control-Expose-Headers', 'Content-Length, Accept-Ranges, Content-Range')
        self.send_header('Accept-Ranges', 'bytes')
        super().end_headers()

    def do_OPTIONS(self):
        self.send_response(200, "ok")
        self.end_headers()


class LocalTCPServer(socketserver.TCPServer):
    allow_reuse_address = True


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='Local range server for test media and PS3 firmware')
    parser.add_argument('port', nargs='?', type=int, default=8000)
    parser.add_argument('--directory', type=Path, default=Path.cwd(), help='directory containing ISO files')
    parser.add_argument('--firmware', type=Path,
                        default=Path(__file__).resolve().parents[3] / 'PS3UPDAT.PUP',
                        help='private local PS3UPDAT.PUP path (never copied into the web root)')
    args = parser.parse_args()
    CORSRequestHandler.firmware_path = args.firmware.resolve()
    handler = partial(CORSRequestHandler, directory=str(args.directory.resolve()))
    with LocalTCPServer(("127.0.0.1", args.port), handler) as httpd:
        print(f"Serving media on 127.0.0.1 port {args.port} from {args.directory.resolve()}")
        print(f"Serving only configured firmware as /_firmware/PS3UPDAT.PUP ({args.firmware.resolve()})")
        print("COOP/COEP and CORS headers enabled")
        httpd.serve_forever()

