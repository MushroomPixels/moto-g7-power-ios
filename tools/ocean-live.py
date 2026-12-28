#!/usr/bin/env python3
"""Live view of the phone's screen in a browser, about one frame a second.

    tools/ocean-live.py [--port 8765] [--scale 2]

Grabs frames with tools/ocean-screenshot.py's shot() (the kernel's UDP 5141
screenshot channel, half resolution by default) in a loop and serves the
newest one on http://127.0.0.1:PORT/ (a page that reloads the image). Only
listens on localhost. Ctrl-C to stop.
SPDX-License-Identifier: MIT
"""
import argparse
import http.server
import importlib.util
import os
import threading
import time

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("ocean_screenshot", os.path.join(here, "ocean-screenshot.py"))
ss = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ss)

latest = {"png": b"", "t": 0.0, "err": "waiting for the first frame"}
lock = threading.Lock()

PAGE = b"""<!doctype html><meta charset=utf-8><title>phone live view</title>
<style>body{margin:0;background:#111;color:#aaa;font:13px sans-serif;text-align:center}
img{height:96vh;image-rendering:auto;margin-top:1vh}</style>
<img id=s src="/frame.png"><div id=i></div>
<script>
const s=document.getElementById('s'),i=document.getElementById('i');
async function tick(){
  try{const r=await fetch('/info');i.textContent=await r.text();}catch(e){i.textContent='no server';}
  s.src='/frame.png?'+Date.now(); setTimeout(tick,700);
}
tick();
</script>"""


def grab(scale):
    import tempfile
    tmp = os.path.join(tempfile.gettempdir(), "ocean-live-frame.png")
    while True:
        try:
            w, h, rgb, _lost = ss.shot(scale, timeout=5.0)
            ss.png(tmp, w, h, rgb)
            with open(tmp, "rb") as f:
                data = f.read()
            with lock:
                latest.update(png=data, t=time.time(), err="")
        except Exception as e:  # phone rebooting, link down: keep trying
            with lock:
                latest["err"] = str(e)
            time.sleep(1.0)


class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        with lock:
            png, t, err = latest["png"], latest["t"], latest["err"]
        if self.path.startswith("/frame.png"):
            body, ctype = png, "image/png"
        elif self.path.startswith("/info"):
            age = time.time() - t if t else -1
            body = (f"frame {age:.1f} s old" if t else "no frame yet") + (f"; {err}" if err else "")
            body, ctype = body.encode(), "text/plain"
        else:
            body, ctype = PAGE, "text/html"
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--scale", type=int, default=2, help="1 = full 720x1520 (slower), 2 = half")
    a = ap.parse_args()
    threading.Thread(target=grab, args=(a.scale,), daemon=True).start()
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", a.port), H)
    print(f"live view on http://127.0.0.1:{a.port}/")
    srv.serve_forever()


if __name__ == "__main__":
    main()
