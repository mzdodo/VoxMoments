#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mcp_probe.py — VoxMoments 内嵌 MCP 服务器的端到端探针（只依赖标准库）。"""
import argparse
import base64
import http.client
import io
import json
import os
import subprocess
import sys
import tempfile
import time

if hasattr(sys.stdout, "buffer"):
    sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

HERE = os.path.dirname(os.path.abspath(__file__))


def safe_json(text):
    try:
        v = json.loads(text)
        return v if isinstance(v, dict) else {}
    except Exception:
        return {}


class Client:
    """每次调用新建连接（服务器 Connection: close），确保出错也关闭套接字。"""

    def __init__(self, port):
        self.port = port

    def post(self, payload_text, extra_headers=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=90)
        try:
            headers = {"Content-Type": "application/json",
                       "Accept": "application/json, text/event-stream"}
            if extra_headers:
                headers.update(extra_headers)
            conn.request("POST", "/mcp", payload_text.encode("utf-8"), headers)
            resp = conn.getresponse()
            body = resp.read().decode("utf-8", "replace")
            return resp.status, body
        finally:
            conn.close()

    def get(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=15)
        try:
            conn.request("GET", "/mcp")
            resp = conn.getresponse()
            body = resp.read().decode("utf-8", "replace")
            return resp.status, body
        finally:
            conn.close()

    def rpc(self, method, params=None, msg_id=1, extra_headers=None):
        m = {"jsonrpc": "2.0", "id": msg_id, "method": method}
        if params is not None:
            m["params"] = params
        status, body = self.post(json.dumps(m, ensure_ascii=False), extra_headers)
        try:
            parsed = json.loads(body) if body else {}
        except Exception:
            parsed = {"_raw": body}
        return status, parsed

    def call(self, tool, args=None, msg_id=100):
        """tools/call：返回 (isError, text)。协议级 error 同样视为错误返回。"""
        status, r = self.rpc("tools/call", {"name": tool, "arguments": args or {}}, msg_id)
        if status != 200:
            return True, "%s: HTTP %d" % (tool, status)
        if "error" in r:
            return True, json.dumps(r["error"], ensure_ascii=False)
        result = r.get("result")
        if not isinstance(result, dict):
            return True, "%s: missing result" % tool
        text = ""
        for item in result.get("content", []):
            if isinstance(item, dict) and item.get("type") == "text":
                text += item.get("text", "")
        return bool(result.get("isError", False)), text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default=os.path.join(
        HERE, "..", "..", "build", "VoxMoments_artefacts", "Release", "VoxMoments.exe"))
    ap.add_argument("--port", type=int, default=8732)
    ap.add_argument("--plugin", default="API-2500")
    args = ap.parse_args()
    exe = os.path.abspath(args.exe)
    if not os.path.exists(exe):
        print("EXE 不存在:", exe)
        return 2

    results = []

    def check(name, ok, note=""):
        results.append({"name": name, "ok": bool(ok), "note": str(note)[:300]})
        print(("PASS" if ok else "FAIL"), name, ("| " + str(note)[:200]) if note else "")

    subprocess.run(["taskkill", "/F", "/IM", "VoxMoments.exe"], capture_output=True)
    time.sleep(1)

    out = os.path.join(tempfile.gettempdir(), "vm_mcp_probe_out.wav")
    vmp = os.path.join(tempfile.gettempdir(), "vm_mcp_probe.vmp")
    proc = subprocess.Popen([exe, "--mcp-selftest"])
    finished = False
    try:
        up = False
        for _ in range(60):
            if proc.poll() is not None:
                break
            time.sleep(0.5)
            c = http.client.HTTPConnection("127.0.0.1", args.port, timeout=2)
            try:
                c.request("GET", "/mcp")
                c.getresponse().read()
                up = True
                break
            except Exception:
                pass
            finally:
                c.close()
        check("server-up", up, "端口 %d" % args.port)
        if not up:
            finish(results, 1, proc)
            finished = True
            return 1

        cli = Client(args.port)

        # ---- initialize / initialized / tools/list ----
        st, r = cli.rpc("initialize", {"protocolVersion": "2025-06-18",
                                       "capabilities": {},
                                       "clientInfo": {"name": "mcp_probe", "version": "1"}}, 1)
        res = r.get("result", {})
        check("initialize",
              st == 200 and res.get("protocolVersion") == "2025-06-18"
              and res.get("serverInfo", {}).get("name") == "VoxMoments",
              res.get("protocolVersion"))
        st2, _ = cli.post(json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}))
        check("initialized→202", st2 == 202, "HTTP %d" % st2)

        st, r = cli.rpc("tools/list", {}, 2)
        tools = r.get("result", {}).get("tools", [])
        names = {t.get("name") for t in tools}
        check("tools/list>=28", len(tools) >= 28, "%d 个工具" % len(tools))
        expected = {"get_state", "screenshot", "load_audio", "load_words", "asr", "asr_cancel",
                    "select", "set_caret", "set_selection_time", "search", "search_step",
                    "apply_moment", "remove_moment", "reset", "set_level", "set_pan",
                    "load_plugin", "clear_slot", "set_bypass", "scan_plugins",
                    "play_selection", "play_all", "stop", "arm_loop",
                    "save_project", "open_project", "export",
                    "list_devices", "set_device", "set_tier", "normalise_loudness", "quit"}
        missing = expected - names
        check("工具表完整", not missing, "缺 %s" % sorted(missing) if missing else "")

        # ---- get_state ----
        err, text = cli.call("get_state")
        st0 = safe_json(text) if not err else {}
        check("get_state", not err and "audio" in st0 and "moments" in st0)

        # ---- 素材 ----
        clip = os.path.join(HERE, "clip.wav")
        words = os.path.join(HERE, "words_asr.json")
        err, text = cli.call("load_audio", {"path": clip}, 10)
        check("load_audio", not err, text)
        err, text = cli.call("load_words", {"path": words}, 11)
        check("load_words", not err and safe_json(text).get("wordCount") == 27, text)

        # ---- 响度逐窗拉平 + 恢复 ----
        err, text = cli.call("normalise_loudness", {"targetLufs": -16, "rangeDb": 12}, 11)
        lz = safe_json(text) if not err else {}
        check("normalise_loudness", not err and lz.get("ok") and " LUFS" in str(lz.get("summary", "")), text)
        err, text = cli.call("normalise_loudness", {"restore": True}, 11)
        check("loudness restore", not err and safe_json(text).get("restore") is True, text)

        # ---- 选区 + 电平 + 应用 ----
        err, text = cli.call("select", {"first": 5, "last": 10}, 12)
        sel = safe_json(text) if not err else {}
        check("select 5,10", not err and sel.get("first") == 5 and sel.get("last") == 10, text)
        err, text = cli.call("set_level", {"db": 3.0}, 13)
        check("set_level 3dB", not err and abs(safe_json(text).get("levelDb", 0) - 3.0) < 1e-3, text)
        err, text = cli.call("apply_moment", {}, 14)
        check("apply_moment", not err and safe_json(text).get("momentCount") == 1, text)
        err, text = cli.call("get_state", {}, 15)
        st1 = safe_json(text) if not err else {}
        m0 = (st1.get("moments") or [{}])[0]
        check("state.moments==1 且区间正确",
              len(st1.get("moments", [])) == 1 and m0.get("firstWord") == 5
              and m0.get("lastWord") == 10 and abs(m0.get("gainDb", 0) - 3.0) < 1e-3,
              m0)

        # ---- 精确时间选区 ----
        err, text = cli.call("set_selection_time", {"start": 1.0, "end": 2.5}, 16)
        s2 = safe_json(text) if not err else {}
        check("set_selection_time",
              not err and abs(s2.get("start", 0) - 1.0) < 1e-6 and abs(s2.get("end", 0) - 2.5) < 1e-6,
              text)

        # ---- 播放 ----
        err, text = cli.call("play_selection", {}, 17)
        check("play_selection", not err, text)
        time.sleep(0.6)
        err, text = cli.call("stop", {}, 18)
        check("stop", not err, text)

        # ---- 插件（缺插件跳过） ----
        err, text = cli.call("load_plugin", {"slot": 1, "name": args.plugin}, 19)
        if err and ("没有名字含" in text or "插件清单" in text):
            check("load_plugin %s（跳过）" % args.plugin, True, "本机无此插件：%s" % text[:80])
        else:
            check("load_plugin %s" % args.plugin, not err, text)
            err, text = cli.call("set_bypass", {"slot": 1, "on": True}, 20)
            check("set_bypass on", not err and safe_json(text).get("bypassed") is True, text)
            err, text = cli.call("clear_slot", {"slot": 1}, 21)
            check("clear_slot", not err, text)

        # ---- 导出 + 覆写导出回归 ----
        if os.path.exists(out):
            os.remove(out)
        err, text = cli.call("export", {"path": out}, 22)
        check("export started", not err and safe_json(text).get("started") is True, text)
        exported = False
        t0 = time.time()
        while time.time() - t0 < 180:
            time.sleep(1.0)
            err, text = cli.call("get_state", {}, 23)
            stx = safe_json(text) if not err else {}
            if not err and not stx.get("busy") and os.path.exists(out) and os.path.getsize(out) > 10000:
                exported = True
                break
        first_size = os.path.getsize(out) if os.path.exists(out) else -1
        check("export 落盘", exported, "%d bytes" % first_size)

        # 覆写导出同一文件，体积必须与首次一致（不能追加翻倍）
        err, text = cli.call("export", {"path": out}, 231)
        overwrite_ok = False
        if not err:
            t0 = time.time()
            while time.time() - t0 < 180:
                time.sleep(0.5)
                err2, text2 = cli.call("get_state", {}, 232)
                stx2 = safe_json(text2) if not err2 else {}
                if not err2 and not stx2.get("busy"):
                    overwrite_ok = os.path.exists(out) and os.path.getsize(out) == first_size
                    break
        check("export 覆写不追加", overwrite_ok, "size=%d vs %d" % (
            os.path.getsize(out) if os.path.exists(out) else -1, first_size))

        # ---- 截图 ----
        err, text = cli.call("screenshot", {}, 24)
        png_ok = False
        if not err and text.startswith("data:image/png;base64,"):
            try:
                raw = base64.b64decode(text.split(",", 1)[1])
                png_ok = raw[:8] == b"\x89PNG\r\n\x1a\n" and len(raw) > 5000
            except Exception:
                png_ok = False
        check("screenshot PNG", png_ok, "isError=%s" % err)

        # ---- 工程二次覆写 + 往返 ----
        if os.path.exists(vmp):
            os.remove(vmp)
        err, text = cli.call("save_project", {"path": vmp}, 25)
        check("save_project", not err and os.path.exists(vmp), text)
        # 二次保存到同一路径：不得追加损坏 JSON，且改动必须生效
        err_s2, text_s2 = cli.call("save_project", {"path": vmp}, 251)
        vmp_valid = False
        if not err_s2 and os.path.exists(vmp):
            try:
                with open(vmp, encoding="utf-8") as vf:
                    vmp_obj = json.load(vf)
                vmp_valid = isinstance(vmp_obj, dict) and vmp_obj.get("format") == "VoxMoments-Project"
            except Exception:
                vmp_valid = False
        check("save_project 覆写不追加", vmp_valid, text_s2)

        err, text = cli.call("reset", {}, 26)
        check("reset", not err, text)
        err, text = cli.call("get_state", {}, 27)
        st2_ = safe_json(text) if not err else {}
        check("reset 后 moments==0", len(st2_.get("moments", [])) == 0)
        err, text = cli.call("open_project", {"path": vmp}, 28)
        st3 = safe_json(text) if not err else {}
        check("open_project 往返",
              not err and st3.get("wordCount") == 27 and st3.get("momentCount") == 1, text)

        # ---- 设备与档位（只读 + CPU 档固定行为，不碰用户设备设置） ----
        err, text = cli.call("list_devices", {}, 29)
        ld = safe_json(text) if not err else {}
        check("list_devices", not err and len(ld.get("apiTypes", [])) >= 2, text[:120])
        # 两版档位固定、不再可切：请求 cpu / gpu 都应返回同一固定档位。
        err, t_cpu = cli.call("set_tier", {"tier": "cpu"}, 30)
        err2, t_gpu = cli.call("set_tier", {"tier": "gpu"}, 31)
        jt = safe_json(t_cpu)
        fixed = (not err and not err2
                 and jt.get("tier") in ("cpu", "gpu")
                 and safe_json(t_gpu).get("tier") == jt.get("tier"))
        check("set_tier 固定档位", fixed, t_cpu + " | " + t_gpu)

        # ---- 协议负例 ----
        st, body = cli.post("{{{ 坏 JSON")
        check("坏 JSON→-32700", safe_json(body).get("error", {}).get("code") == -32700, body[:80])
        st, r = cli.rpc("nonexistent/method", {}, 99)
        check("未知方法→-32601", r.get("error", {}).get("code") == -32601, str(r)[:80])
        st, body = cli.get()
        check("GET→405", st == 405, "HTTP %d" % st)
        for label, origin in [
            ("越权 Origin→403", "http://evil.example.com"),
            ("Origin 子域伪装→403", "http://localhost.evil.com"),
            ("Origin userinfo 绕过→403", "http://localhost:80@evil.com"),
            ("Origin IPv6 后缀绕过→403", "http://[::1].evil.com"),
        ]:
            st, _ = cli.post('{"jsonrpc":"2.0","id":1,"method":"ping"}', {"Origin": origin})
            check(label, st == 403, "HTTP %d" % st)
        st, body = cli.post('{"jsonrpc":"2.0","id":1,"method":"ping"}',
                            {"Origin": "http://127.0.0.1:8732"})
        check("Origin 127.0.0.1→200", st == 200 and safe_json(body).get("result") == {}, body[:80])

        finish(results, 0, proc)
        finished = True
    except Exception as exc:
        check("unhandled-exception", False, repr(exc))
    finally:
        if not finished:
            finish(results, 1, proc)
        try:
            proc.kill()
        except Exception:
            pass
        for tmpf in (out, vmp):
            if os.path.exists(tmpf):
                try:
                    os.remove(tmpf)
                except OSError:
                    pass
    bad = [r for r in results if not r["ok"]]
    print("\n== %d/%d 通过 ==" % (len(results) - len(bad), len(results)))
    return 0 if not bad else 1


def finish(results, code, proc):
    gate = "pass" if results and all(r["ok"] for r in results) else "fail"
    out = {"gate": gate, "ts": time.strftime("%Y-%m-%d %H:%M:%S"), "results": results}
    path = os.path.join(tempfile.gettempdir(), "vm_mcp_test.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(out, f, ensure_ascii=False, indent=1)
    print("gate=%s ->" % gate, path)


if __name__ == "__main__":
    sys.exit(main())
