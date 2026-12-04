#!/usr/bin/env python3
import http.server
import socketserver
import sys
import re

class CORSRequestHandler(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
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
        self.send_header('Access-Control-Allow-Origin', '*')
        self.send_header('Access-Control-Allow-Methods', 'GET, OPTIONS')
        self.send_header('Access-Control-Allow-Headers', '*')
        self.send_header('Access-Control-Expose-Headers', 'Content-Length, Accept-Ranges, Content-Range')
        self.send_header('Accept-Ranges', 'bytes')
        super().end_headers()

    def do_OPTIONS(self):
        self.send_response(200, "ok")
        self.end_headers()


class LocalTCPServer(socketserver.TCPServer):
    allow_reuse_address = True


if __name__ == '__main__':
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8000
    with LocalTCPServer(("127.0.0.1", port), CORSRequestHandler) as httpd:
        print(f"Serving HTTP on 127.0.0.1 port {port} (http://127.0.0.1:{port}/)")
        print("COOP/COEP and CORS headers enabled")
        httpd.serve_forever()

