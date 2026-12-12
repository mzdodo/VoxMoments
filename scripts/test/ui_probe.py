"""VoxMoments UI probe: launch the exe, optionally post clicks, capture the window, close/kill, report."""
import argparse
import ctypes
import io
import json
import subprocess
import sys
import time
from ctypes import wintypes

if hasattr(sys.stdout, "buffer"):
    sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
WM_CLOSE = 0x0010
WM_NULL = 0x0000
WM_MOUSEMOVE = 0x0200
WM_LBUTTONDOWN = 0x0201
WM_LBUTTONUP = 0x0202

# 物理像素坐标：避免 DPI 虚拟化导致截图与点击坐标对不上
try:
    user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))  # PER_MONITOR_AWARE_V2
except Exception:  # noqa: BLE001
    pass

# 64 位下显式声明全部 Win32 API 签名，避免 HWND / 指针被截断为 32 位 int
user32.GetWindowDC.restype = wintypes.HDC
user32.GetWindowDC.argtypes = [wintypes.HWND]
user32.ReleaseDC.argtypes = [wintypes.HWND, wintypes.HDC]
user32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
user32.GetClientRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.ClientToScreen.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]
user32.PrintWindow.argtypes = [wintypes.HWND, wintypes.HDC, wintypes.UINT]
user32.keybd_event.argtypes = [wintypes.BYTE, wintypes.BYTE, wintypes.DWORD, ctypes.c_void_p]
user32.mouse_event.argtypes = [wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p]
user32.VkKeyScanW.argtypes = [wintypes.WCHAR]
user32.VkKeyScanW.restype = ctypes.c_short
user32.MapVirtualKeyW.argtypes = [wintypes.UINT, wintypes.UINT]
user32.MapVirtualKeyW.restype = wintypes.UINT
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.GetWindowThreadProcessId.restype = wintypes.DWORD
user32.IsWindowVisible.argtypes = [wintypes.HWND]
user32.IsWindowVisible.restype = wintypes.BOOL
user32.SendMessageTimeoutW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM,
                                       wintypes.UINT, wintypes.UINT, ctypes.POINTER(ctypes.c_size_t)]
user32.SendMessageTimeoutW.restype = ctypes.c_size_t
user32.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
user32.GetWindowTextW.restype = ctypes.c_int
user32.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
user32.ShowWindow.restype = wintypes.BOOL
user32.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int,
                                ctypes.c_int, ctypes.c_int, wintypes.UINT]
user32.SetWindowPos.restype = wintypes.BOOL
user32.SetForegroundWindow.argtypes = [wintypes.HWND]
user32.SetForegroundWindow.restype = wintypes.BOOL
user32.BringWindowToTop.argtypes = [wintypes.HWND]
user32.BringWindowToTop.restype = wintypes.BOOL
user32.SetCursorPos.argtypes = [ctypes.c_int, ctypes.c_int]
user32.GetCursorPos.argtypes = [ctypes.POINTER(wintypes.POINT)]
user32.GetSystemMetrics.argtypes = [ctypes.c_int]
user32.GetSystemMetrics.restype = ctypes.c_int


def _abs_mouse_move(x, y):
    vx = user32.GetSystemMetrics(76)   # SM_XVIRTUALSCREEN
    vy = user32.GetSystemMetrics(77)   # SM_YVIRTUALSCREEN
    vw = max(2, user32.GetSystemMetrics(78))  # SM_CXVIRTUALSCREEN
    vh = max(2, user32.GetSystemMetrics(79))  # SM_CYVIRTUALSCREEN
    nx = int((x - vx) * 65535 / (vw - 1))
    ny = int((y - vy) * 65535 / (vh - 1))
    # MOUSEEVENTF_MOVE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_ABSOLUTE
    user32.mouse_event(0x0001 | 0x4000 | 0x8000, nx, ny, 0, 0)


def find_windows(pid):
    found = []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def cb(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(hwnd):
            res = ctypes.c_size_t()
            found.append((hwnd, user32.SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, 2, 2000, ctypes.byref(res))))
        return True

    user32.EnumWindows(cb, 0)
    return found


def is_hung(hwnd):
    res = ctypes.c_size_t()
    return user32.SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, 2, 1500, ctypes.byref(res)) == 0


def main_window(pid):
    wins = find_windows(pid)
    if not wins:
        return None
    best, best_area = None, 0
    for h, _ in wins:
        r = wintypes.RECT()
        user32.GetWindowRect(h, ctypes.byref(r))
        area = max(0, r.right - r.left) * max(0, r.bottom - r.top)
        if area > best_area:
            best, best_area = h, area
    return best


def print_window(hwnd, path):
    from PIL import Image

    gdi32.CreateCompatibleDC.restype = wintypes.HDC
    gdi32.CreateCompatibleDC.argtypes = [wintypes.HDC]
    gdi32.CreateCompatibleBitmap.restype = wintypes.HBITMAP
    gdi32.CreateCompatibleBitmap.argtypes = [wintypes.HDC, ctypes.c_int, ctypes.c_int]
    gdi32.SelectObject.restype = wintypes.HGDIOBJ
    gdi32.SelectObject.argtypes = [wintypes.HDC, wintypes.HGDIOBJ]
    gdi32.GetDIBits.argtypes = [wintypes.HDC, wintypes.HBITMAP, wintypes.UINT, wintypes.UINT,
                                ctypes.c_void_p, ctypes.c_void_p, wintypes.UINT]
    gdi32.DeleteObject.argtypes = [wintypes.HGDIOBJ]
    gdi32.DeleteDC.argtypes = [wintypes.HDC]

    r = wintypes.RECT()
    user32.GetWindowRect(hwnd, ctypes.byref(r))
    w, h = r.right - r.left, r.bottom - r.top
    if w <= 0 or h <= 0:
        raise ValueError(f"window has zero area ({w}x{h})")

    hdc_window = user32.GetWindowDC(hwnd)
    hdc_mem = None
    bmp = None
    old_bmp = None
    try:
        hdc_mem = gdi32.CreateCompatibleDC(hdc_window)
        bmp = gdi32.CreateCompatibleBitmap(hdc_window, w, h)
        old_bmp = gdi32.SelectObject(hdc_mem, bmp)
        user32.PrintWindow(hwnd, hdc_mem, 2)  # PW_RENDERFULLBUFFER

        class BMI(ctypes.Structure):
            _fields_ = [("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG),
                        ("biPlanes", wintypes.WORD), ("biBitCount", wintypes.WORD),
                        ("biCompression", wintypes.DWORD), ("biSizeImage", wintypes.DWORD),
                        ("biXPelsPerMeter", wintypes.LONG), ("biYPelsPerMeter", wintypes.LONG),
                        ("biClrUsed", wintypes.DWORD), ("biClrImportant", wintypes.DWORD)]

        bmi = BMI()
        bmi.biSize = ctypes.sizeof(BMI)
        bmi.biWidth, bmi.biHeight, bmi.biPlanes, bmi.biBitCount = w, -h, 1, 32
        buf = ctypes.create_string_buffer(w * h * 4)
        gdi32.GetDIBits(hdc_mem, bmp, 0, h, buf, ctypes.byref(bmi), 0)
        Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB").save(path)
    finally:
        if hdc_mem and old_bmp:
            gdi32.SelectObject(hdc_mem, old_bmp)
        if bmp:
            gdi32.DeleteObject(bmp)
        if hdc_mem:
            gdi32.DeleteDC(hdc_mem)
        if hdc_window:
            user32.ReleaseDC(hwnd, hdc_window)
    return w, h


def click(hwnd, fx, fy, ctrl=False, right=False):
    r = wintypes.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(r))
    pt = wintypes.POINT(int(r.right * fx), int(r.bottom * fy))
    user32.ClientToScreen(hwnd, ctypes.byref(pt))
    user32.SetCursorPos(pt.x, pt.y)
    time.sleep(0.15)
    if ctrl:
        user32.keybd_event(0x11, 0, 0, 0)          # VK_CONTROL down
        time.sleep(0.12)
    try:
        down, up = (0x0008, 0x0010) if right else (0x0002, 0x0004)
        user32.mouse_event(down, 0, 0, 0, 0)
        time.sleep(0.08)
        user32.mouse_event(up, 0, 0, 0, 0)
        time.sleep(0.15)
    finally:
        if ctrl:
            user32.keybd_event(0x11, 0, 0x0002, 0)     # VK_CONTROL up
            time.sleep(0.1)
    return pt.x, pt.y


def drag(hwnd, x1, y1, x2, y2, steps=24, step_delay=0.02):
    r = wintypes.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(r))
    p1 = wintypes.POINT(int(r.right * x1), int(r.bottom * y1))
    p2 = wintypes.POINT(int(r.right * x2), int(r.bottom * y2))
    user32.ClientToScreen(hwnd, ctypes.byref(p1))
    user32.ClientToScreen(hwnd, ctypes.byref(p2))

    _abs_mouse_move(p1.x, p1.y)
    time.sleep(0.25)
    user32.mouse_event(0x0002, 0, 0, 0, 0)  # LEFTDOWN
    try:
        time.sleep(0.12)
        for i in range(1, steps + 1):
            _abs_mouse_move(int(p1.x + (p2.x - p1.x) * i / steps),
                            int(p1.y + (p2.y - p1.y) * i / steps))
            time.sleep(step_delay)
        time.sleep(0.15)
    finally:
        user32.mouse_event(0x0004, 0, 0, 0, 0)  # LEFTUP
    time.sleep(0.2)
    return (p1.x, p1.y), (p2.x, p2.y)


def shot_all_windows(pid, prefix):
    out = []
    for i, (hwnd, _) in enumerate(find_windows(pid)):
        buf = ctypes.create_unicode_buffer(512)
        user32.GetWindowTextW(hwnd, buf, 512)
        title = buf.value or "untitled"
        path = "%s_%d.png" % (prefix, i)
        try:
            w, h = print_window(hwnd, path)
            out.append({"title": title, "path": path, "size": [w, h]})
        except Exception as e:  # noqa: BLE001
            out.append({"title": title, "error": repr(e)})
    return out


def screen_click(sx, sy):
    _abs_mouse_move(sx, sy)
    time.sleep(0.2)
    user32.mouse_event(0x0002, 0, 0, 0, 0)
    time.sleep(0.1)
    user32.mouse_event(0x0004, 0, 0, 0, 0)
    time.sleep(0.2)
    return sx, sy


def hover(hwnd, x, y):
    r = wintypes.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(r))
    p = wintypes.POINT(int(r.right * x), int(r.bottom * y))
    user32.ClientToScreen(hwnd, ctypes.byref(p))
    _abs_mouse_move(p.x, p.y)
    time.sleep(0.35)
    actual = wintypes.POINT()
    user32.GetCursorPos(ctypes.byref(actual))
    return actual.x, actual.y


def post_key(hwnd, vk):
    # Win32 lParam: bits 0..15 = repeat count (1), bits 16..23 = scan code
    scan = user32.MapVirtualKeyW(vk, 0) & 0xFF
    user32.PostMessageW(hwnd, 0x0100, vk, 1 | (scan << 16))                             # WM_KEYDOWN
    time.sleep(0.05)
    user32.PostMessageW(hwnd, 0x0101, vk, 1 | (scan << 16) | (1 << 30) | (1 << 31))    # WM_KEYUP
    time.sleep(0.05)


def bring_to_front(hwnd):
    user32.ShowWindow(hwnd, 9)             # SW_RESTORE
    # HWND_TOPMOST = (HWND)-1
    user32.SetWindowPos(hwnd, wintypes.HWND(-1), 0, 0, 0, 0, 0x0001 | 0x0040)
    try:
        user32.SetForegroundWindow(hwnd)
    except Exception:
        pass
    user32.BringWindowToTop(hwnd)
    time.sleep(0.6)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--exe-arg", action="append", default=[])
    ap.add_argument("--wait", type=float, default=8.0)
    ap.add_argument("--shot", action="append", default=[])
    ap.add_argument("--shot-at", action="append", default=[], help="T:path, in seconds after launch")
    ap.add_argument("--screen-shot-at", action="append", default=[])
    ap.add_argument("--click", action="append", default=[])
    ap.add_argument("--ctrl-click", action="append", default=[])
    ap.add_argument("--right-click", action="append", default=[])
    ap.add_argument("--drag", action="append", default=[])
    ap.add_argument("--hover", action="append", default=[])
    ap.add_argument("--type", action="append", default=[])
    ap.add_argument("--resize", action="append", default=[])
    ap.add_argument("--move", action="append", default=[])
    ap.add_argument("--shot-all-windows", action="append", default=[])
    ap.add_argument("--screen-click", action="append", default=[])
    ap.add_argument("--key", action="append", default=[])
    ap.add_argument("--close-at", type=float, default=0.0)
    ap.add_argument("--kill-at", type=float, default=0.0)
    ap.add_argument("--list-windows", action="store_true")
    ap.add_argument("--timeout", type=float, default=900.0)
    a = ap.parse_args()

    # 先解析全部 CLI 参数，出错时不遗留孤儿进程
    shots = [(a.wait, p) for p in a.shot] + [(float(s.split(":", 1)[0]), s.split(":", 1)[1]) for s in a.shot_at]
    screen_shots = [(float(s.split(":", 1)[0]), s.split(":", 1)[1]) for s in a.screen_shot_at]
    clicks = []
    for c in a.click:
        ts, xs, ys = c.split(":")
        clicks.append((float(ts), float(xs), float(ys), False, False))
    for c in a.ctrl_click:
        ts, xs, ys = c.split(":")
        clicks.append((float(ts), float(xs), float(ys), True, False))
    for c in a.right_click:
        ts, xs, ys = c.split(":")
        clicks.append((float(ts), float(xs), float(ys), False, True))
    drags = []
    for d in a.drag:
        ts, x1, y1, x2, y2 = d.split(":")
        drags.append((float(ts), (float(x1), float(y1), float(x2), float(y2))))
    hovers = []
    for h in a.hover:
        ts, xs, ys = h.split(":")
        hovers.append((float(ts), (float(xs), float(ys))))
    types = []
    for ty in a.type:
        ts, text = ty.split(":", 1)
        types.append((float(ts), text))
    resizes = []
    for z in a.resize:
        ts, w, h = z.split(":")
        resizes.append((float(ts), (int(w), int(h))))
    moves = []
    for m in a.move:
        ts, x, y = m.split(":")
        moves.append((float(ts), (int(x), int(y))))
    shot_windows = []
    for s in a.shot_all_windows:
        ts, prefix = s.split(":", 1)
        shot_windows.append((float(ts), prefix))
    screen_clicks = []
    for c in a.screen_click:
        ts, xs, ys = c.split(":")
        screen_clicks.append((float(ts), (float(xs), float(ys))))
    VK = {"space": 0x20, "enter": 0x0D, "tab": 0x09, "esc": 0x1B, "backspace": 0x08}
    keys = []
    for k in a.key:
        ts, name = k.split(":", 1)
        key = name.strip().lower()
        keys.append((float(ts), VK[key] if key in VK else int(name, 0)))
    events = sorted([(t, "shot", p) for t, p in shots] + [(t, "screen-shot", p) for t, p in screen_shots]
                    + [(t, "move", payload) for t, payload in moves]
                    + [(t, "click", (x, y, c, r)) for t, x, y, c, r in clicks]
                    + [(t, "drag", payload) for t, payload in drags]
                    + [(t, "hover", payload) for t, payload in hovers]
                    + [(t, "type", payload) for t, payload in types]
                    + [(t, "resize", payload) for t, payload in resizes]
                    + [(t, "key", payload) for t, payload in keys]
                    + [(t, "screen-click", payload) for t, payload in screen_clicks]
                    + [(t, "shot-all-windows", payload) for t, payload in shot_windows]
                    + [(t, "event", n) for t, n in [(a.close_at, "close"), (a.kill_at, "kill")] if t > 0])

    t0 = time.time()
    proc = subprocess.Popen([a.exe] + a.exe_arg)
    out = {"exe_args": a.exe_arg}
    try:
        for t, kind, payload in events:
            remain = t - (time.time() - t0)
            if remain > 0:
                time.sleep(remain)
            if proc.poll() is not None:
                break
            # 不依赖 hwnd 的事件即便无可见窗口也要执行（尤其 kill-at，防 900s 干等）
            if kind == "event" and payload == "kill":
                proc.kill()
                out["killed_at"] = round(time.time() - t0, 1)
                continue
            if kind == "screen-shot":
                try:
                    from PIL import ImageGrab
                    ImageGrab.grab().save(payload)
                    out.setdefault("screen_shots", []).append({"t": t, "path": payload})
                except Exception as e:  # noqa: BLE001
                    out.setdefault("errors", []).append(f"screen-shot {t}s: {e!r}")
                continue
            if kind == "screen-click":
                sx, sy = screen_click(*payload)
                out.setdefault("screen_clicks", []).append({"t": t, "at": list(payload), "used": [sx, sy]})
                continue

            hwnd = main_window(proc.pid)
            if hwnd is None:
                out.setdefault("errors", []).append(f"no window at {t}s")
                continue
            if kind == "shot":
                try:
                    w, h = print_window(hwnd, payload)
                    out.setdefault("shots", []).append({"t": t, "path": payload, "size": [w, h]})
                except Exception as e:  # noqa: BLE001
                    out.setdefault("errors", []).append(f"shot {t}s: {e!r}")
            elif kind == "click":
                bring_to_front(hwnd)
                sx, sy = click(hwnd, payload[0], payload[1], ctrl=payload[2], right=payload[3])
                out.setdefault("clicks", []).append({"t": t, "at": list(payload[:2]),
                                                     "ctrl": payload[2], "right": payload[3],
                                                     "screen": [sx, sy]})
            elif kind == "drag":
                bring_to_front(hwnd)
                a1, a2 = drag(hwnd, *payload)
                out.setdefault("drags", []).append({"t": t, "from": list(a1), "to": list(a2)})
            elif kind == "type":
                bring_to_front(hwnd)
                for ch in payload:
                    vk = user32.VkKeyScanW(ch)
                    if vk == -1:
                        continue
                    scan = user32.MapVirtualKeyW(vk & 0xFF, 0)
                    shift = (vk >> 8) & 0x1
                    if shift:
                        user32.keybd_event(0x10, 0, 0, 0)
                    try:
                        user32.keybd_event(vk & 0xFF, scan, 0, 0)
                        user32.keybd_event(vk & 0xFF, scan, 0x2, 0)
                    finally:
                        if shift:
                            user32.keybd_event(0x10, 0, 0x2, 0)
                    time.sleep(0.03)
                out.setdefault("types", []).append({"t": t, "text": payload})
            elif kind == "shot-all-windows":
                out.setdefault("window_shots", []).extend(shot_all_windows(proc.pid, payload))
            elif kind == "key":
                bring_to_front(hwnd)
                post_key(hwnd, payload)
                out.setdefault("keys", []).append({"t": t, "vk": payload})
            elif kind == "hover":
                bring_to_front(hwnd)
                sx, sy = hover(hwnd, *payload)
                out.setdefault("hovers", []).append({"t": t, "at": list(payload), "screen": [sx, sy]})
            elif kind == "resize":
                w, h = payload
                user32.SetWindowPos(hwnd, wintypes.HWND(0), 0, 0, w, h, 0x0002 | 0x0004)  # NOMOVE | NOZORDER
                out.setdefault("resizes", []).append({"t": t, "size": [w, h]})
            elif kind == "move":
                x, y = payload
                # SWP_NOSIZE (0x0001) | SWP_NOZORDER (0x0004) | SWP_SHOWWINDOW (0x0040)
                user32.SetWindowPos(hwnd, wintypes.HWND(0), x, y, 0, 0, 0x0001 | 0x0004 | 0x0040)
                rr = wintypes.RECT()
                user32.GetWindowRect(hwnd, ctypes.byref(rr))
                out.setdefault("moves", []).append({"t": t, "at": [x, y], "actual": [rr.left, rr.top]})
            elif payload == "close":
                user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
                out["close_sent_at"] = round(time.time() - t0, 1)

        out["hung"] = None
        if proc.poll() is None:
            hwnd = main_window(proc.pid)
            if hwnd is not None:
                out["hung"] = is_hung(hwnd)
        if a.list_windows:
            wins = []
            for h, _ in find_windows(proc.pid):
                r = wintypes.RECT()
                user32.GetWindowRect(h, ctypes.byref(r))
                buf = ctypes.create_unicode_buffer(512)
                user32.GetWindowTextW(h, buf, 512)
                wins.append({"title": buf.value, "size": [r.right - r.left, r.bottom - r.top],
                             "pos": [r.left, r.top]})
            out["windows"] = wins
        try:
            proc.wait(timeout=a.timeout)
            out["exit_code"] = proc.returncode
        except subprocess.TimeoutExpired:
            proc.kill()
            out["exit_code"] = "TIMEOUT-killed"
        out["elapsed"] = round(time.time() - t0, 1)
        json.dump(out, sys.stdout, ensure_ascii=False)
        print()
    finally:
        if proc.poll() is None:
            try:
                proc.kill()
            except Exception:
                pass


if __name__ == "__main__":
    main()
