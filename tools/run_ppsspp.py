"""Deploy build/psp_dist/PSP/GAME/NSMB to PPSSPP's memstick (with ROM), run PPSSPP,
capture optional screenshots & button presses, and dump nsmb_psp.log + symbolized crashes.

Usage:
  python tools/run_ppsspp.py [seconds] [--shot path.png] [--press t:button ...] [--keep-open]
"""
import argparse, base64, bisect, json, os, re, shutil, socket, struct, subprocess, sys, time
from pathlib import Path

from local_env import ppsspp_dir, pspdev

ROOT = Path(__file__).resolve().parents[1]
PSPDEV = pspdev()
EMU = ppsspp_dir()
GAME = EMU / "memstick" / "PSP" / "GAME" / "NSMB"
DIST = ROOT / "build" / "psp_dist" / "PSP" / "GAME" / "NSMB"
ELF = ROOT / "build" / "psp" / "replumbed.elf"
EMU_LOG = ROOT / "build" / "psp" / "ppsspp.log"
ROM_SRC = ROOT / "New_Super_Mario_Bros_USA_NDS-pSyDS.nds"


class WsDebugger:
    def __init__(self, port=12345):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((
            f"GET /debugger HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Protocol: debugger.ppsspp.org\r\nSec-WebSocket-Version: 13\r\n\r\n"
        ).encode())
        head = b""
        while b"\r\n\r\n" not in head:
            head += self.sock.recv(4096)
        self.extra = head.split(b"\r\n\r\n", 1)[1]

    def read(self, n):
        while len(self.extra) < n:
            self.extra += self.sock.recv(1 << 20)
        out, self.extra = self.extra[:n], self.extra[n:]
        return out

    def frame(self):
        text = b""
        while True:
            head = self.read(2)
            size = head[1] & 127
            if size == 126:
                size = struct.unpack(">H", self.read(2))[0]
            elif size == 127:
                size = struct.unpack(">Q", self.read(8))[0]
            text += self.read(size)
            if head[0] & 0x80:
                return text

    def ask(self, event, **args):
        data = json.dumps({"event": event, "ticket": event, **args}).encode()
        mask = os.urandom(4)
        head = (bytes([0x81, 0xFE]) + struct.pack(">H", len(data))) if len(data) >= 126 else bytes([0x81, 0x80 | len(data)])
        self.sock.sendall(head + mask + bytes(c ^ mask[i & 3] for i, c in enumerate(data)))
        while True:
            reply = json.loads(self.frame())
            if reply.get("ticket") == event or reply.get("event") in (event, "error"):
                return reply

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass


def save_screenshot(path):
    from PIL import Image
    dbg = WsDebugger()
    try:
        dbg.ask("cpu.stepping")
        time.sleep(0.2)
        reply = dbg.ask("gpu.buffer.screenshot", type="base64")
        if not reply.get("width"):
            reply = dbg.ask("gpu.buffer.renderColor", type="base64")
        if reply.get("width"):
            fmt = reply["format"]
            raw = base64.b64decode(reply["base64"])
            w, h = reply["width"], reply["height"]
            if fmt in ("B8G8R8A8_UNORM", "R8G8B8A8_UNORM"):
                mode = "BGRA" if fmt.startswith("B8") else "RGBA"
                img = Image.frombytes("RGBA", (w, h), raw, "raw", mode).convert("RGB")
            elif fmt in ("B5G6R5_UNORM_PACK16", "R5G6B5_UNORM_PACK16"):
                rgb = bytearray(w * h * 3)
                is_bgr = fmt.startswith("B5")
                for i in range(w * h):
                    v = raw[i * 2] | (raw[i * 2 + 1] << 8)
                    c0 = ((v & 0x1F) * 255 + 15) // 31
                    c1 = (((v >> 5) & 0x3F) * 255 + 31) // 63
                    c2 = (((v >> 11) & 0x1F) * 255 + 15) // 31
                    rgb[i * 3 : i * 3 + 3] = (c0, c1, c2) if is_bgr else (c2, c1, c0)
                img = Image.frombytes("RGB", (w, h), bytes(rgb))
            else:
                raise KeyError(fmt)
            if reply.get("flipped"):
                img = img.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
            Path(path).parent.mkdir(parents=True, exist_ok=True)
            img.save(path)
            print(f"Saved screenshot: {path} ({w}x{h}, {fmt})")
        else:
            print("Screenshot failed:", reply)
        dbg.ask("cpu.resume")
    finally:
        dbg.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("seconds", nargs="?", type=float, default=6.0)
    ap.add_argument("--shot", action="append", default=[], help="path.png or time:path.png")
    ap.add_argument("--press", action="append", default=[], help="time:button[:frames] e.g. 4.0:circle:12")
    ap.add_argument("--keep-open", action="store_true")
    args = ap.parse_args()

    GAME.mkdir(parents=True, exist_ok=True)
    for f in DIST.iterdir():
        if f.is_file():
            shutil.copy2(f, GAME / f.name)
    # Copy ROM once if not already in GAME folder
    rom_dst = GAME / ROM_SRC.name
    if ROM_SRC.exists() and (not rom_dst.exists() or rom_dst.stat().st_size != ROM_SRC.stat().st_size):
        shutil.copy2(ROM_SRC, rom_dst)

    log = GAME / "nsmb_psp.log"
    if log.exists():
        log.unlink()
    if EMU_LOG.exists():
        EMU_LOG.unlink()

    presses = []
    for p in args.press:
        parts = p.split(":")
        presses.append((float(parts[0]), parts[1], int(parts[2]) if len(parts) > 2 else 15))
    presses.sort()

    timed_shots = []
    end_shots = []
    for s in args.shot:
        if ":" in s and not re.match(r"^[A-Za-z]:[\\/]", s):
            t_str, path = s.split(":", 1)
            timed_shots.append((float(t_str), path))
        else:
            end_shots.append(s)
    timed_shots.sort()

    exe = EMU / "PPSSPPWindows64.exe"
    si = subprocess.STARTUPINFO()
    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    si.wShowWindow = 1
    emu = subprocess.Popen(
        [str(exe), f"--log={EMU_LOG}", str(GAME / "EBOOT.PBP")],
        cwd=str(EMU),
        startupinfo=si,
    )
    start = time.time()
    while time.time() - start < args.seconds and emu.poll() is None:
        time.sleep(0.15)
        elapsed = time.time() - start
        while presses and elapsed >= presses[0][0]:
            _, btn, dur = presses.pop(0)
            try:
                dbg = WsDebugger()
                r = dbg.ask("input.buttons.press", button=btn, duration=dur)
                dbg.close()
                print(f"Pressed {btn} ({dur}f) at {elapsed:.1f}s -> {r.get('event')}")
            except Exception as e:
                print(f"Press {btn} failed: {e}")
        while timed_shots and elapsed >= timed_shots[0][0]:
            _, spath = timed_shots.pop(0)
            try:
                save_screenshot(spath)
            except Exception as e:
                print(f"Screenshot error ({spath}): {e}")

    for spath in end_shots:
        if emu.poll() is None:
            try:
                save_screenshot(spath)
            except Exception as e:
                print(f"Screenshot error ({spath}): {e}")

    if not args.keep_open and emu.poll() is None:
        emu.terminate()
        try:
            emu.wait(timeout=3)
        except subprocess.TimeoutExpired:
            emu.kill()

    print(f"=== nsmb_psp.log (after {time.time() - start:.1f}s) ===")
    print(log.read_text(encoding="utf-8", errors="replace") if log.exists() else "(NO LOG)")

    if EMU_LOG.exists():
        lines = EMU_LOG.read_text(encoding="utf-8", errors="replace").splitlines()
        hot = [
            l[:180] for l in lines
            if any(w in l for w in ("Invalid", "invalid", "Bad", "Crash", "crash", "Exception", "Unimpl", "SIGSEGV", "z_un_", "Error", "ERROR", "W[", "E["))
        ]
        print(f"=== ppsspp.log: {len(lines)} lines, {len(hot)} flagged ===")
        for l in hot[:25]:
            print(" ", l)
        code = sorted(set(re.findall(r"\b(?:RA|PC|pc|at|from)[:= ]*(0?[89][0-9a-fA-F]{6})\b", "\n".join(hot))))
        if code and ELF.exists():
            nm = subprocess.run([str(PSPDEV / "bin" / "psp-nm.exe"), "-n", str(ELF)],
                                capture_output=True, text=True, errors="replace").stdout.splitlines()
            table = [(int(p[0], 16), p[2]) for p in (l.split() for l in nm) if len(p) == 3 and p[1] in "Tt"]
            print("=== symbolized addresses ===")
            for a in code:
                va = int(a, 16)
                idx = bisect.bisect_right(table, (va, "~")) - 1
                if idx >= 0:
                    print(f"  0x{va:08x} = {table[idx][1]}+{va - table[idx][0]:#x}")


if __name__ == "__main__":
    main()
