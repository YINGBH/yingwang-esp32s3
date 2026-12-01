# -*- coding: utf-8 -*-
"""给 USB 网页工具起一个本地 HTTP 服务。

为什么需要：
  Chrome/Edge 的 Web Serial API 只在**安全上下文**里可用。
  直接双击 index.html（file:// 协议）时，有些浏览器会禁用 navigator.serial，
  表现为页面能打开但"连接串口"按钮点了没反应，或者页面功能不全。
  用 http://127.0.0.1:8765 打开就没这个问题。

用法：
  双击 web\启动网页.cmd（Windows 免安装，用 PowerShell 起服务）
  或手动运行（任何装了 Python 的系统）：
    python web/serve.py [--port 8765] [--bind 127.0.0.1]
  然后浏览器打开 http://127.0.0.1:8765
"""
import argparse
import http.server
import os
import socketserver
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=ROOT, **kwargs)

    def end_headers(self):
        # 不缓存，改了页面刷新就能看到
        self.send_header("Cache-Control", "no-store, no-cache, must-revalidate")
        super().end_headers()

    def log_message(self, fmt, *args):
        return      # 安静点，别刷屏


def main():
    ap = argparse.ArgumentParser(description="给 USB 网页工具起本地 HTTP 服务")
    ap.add_argument("--port", type=int, default=8765, help="监听端口（默认 8765）")
    ap.add_argument("--bind", default="127.0.0.1", help="监听地址（默认只监听本机）")
    a = ap.parse_args()

    os.chdir(ROOT)
    socketserver.TCPServer.allow_reuse_address = True
    try:
        # 多线程：页面可能同时取页面/静态资源，单线程服务会互相阻塞（BUG-87）
        with socketserver.ThreadingTCPServer((a.bind, a.port), Handler) as httpd:
            httpd.daemon_threads = True
            print("=" * 56)
            print(" USB 网页工具已启动")
            print(" 浏览器打开： http://%s:%d" % (a.bind, a.port))
            print(" 目录：      %s" % ROOT)
            print(" 关闭：      按 Ctrl+C 或直接关掉这个窗口")
            print("=" * 56)
            httpd.serve_forever()
    except OSError as e:
        print("端口 %d 起不来：%s" % (a.port, e))
        print("可能已经有服务在跑，直接用 http://%s:%d 试试" % (a.bind, a.port))
        sys.exit(1)
    except KeyboardInterrupt:
        print("\n已停止。")
    except Exception as e:
        print("服务异常：%s: %s" % (type(e).__name__, e), file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
