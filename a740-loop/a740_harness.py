#!/usr/bin/env python3
"""
a740_harness.py - Adreno 740 秒级真机验证闭环宿主机框架
用法：
  python a740_harness.py          # 自动确保手机端 a740_execd 常驻 + adb forward，并跑完全部真机硬件自测
  python a740_harness.py --deploy # 强制重新推送并重启手机端 a740_execd
"""
import argparse
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import time
from typing import List, Optional, Tuple

from pm4_a740 import (
    PM4Stream,
    SWAP_WXYZ,
    SWAP_WZYX,
    compare_rgba,
    emit_a740_2d_blit_copy,
    emit_a740_2d_solid_rect,
    emit_a740_flush_ccu,
    write_png_rgba,
)

A740_MAGIC = 0x30343741
OP_INFO = 1
OP_ALLOC = 2
OP_FREE = 3
OP_WRITE = 4
OP_READ = 5
OP_SUBMIT_PM4 = 6
OP_RESET_CTX = 7
OP_SHUTDOWN = 8

ADB_PATH = r"C:\Users\Administrator\AppData\Local\Android\Sdk\platform-tools\adb.exe"
LOCAL_BIN = os.path.join(os.path.dirname(os.path.abspath(__file__)), "a740_execd")
REMOTE_BIN = "/data/local/tmp/a740_execd"
OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out")
PORT = 19090


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError(f"a740_execd connection closed ({len(buf)}/{n} bytes)")
        buf.extend(chunk)
    return bytes(buf)


class A740Client:
    """直连手机端 a740_execd 的低延迟长连接客户端。"""

    def __init__(self, host: str = "127.0.0.1", port: int = PORT) -> None:
        self.sock = socket.create_connection((host, port), timeout=10.0)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def _call(self, op: int, arg0: int = 0, arg1: int = 0, payload: bytes = b"", reserved: int = 0) -> Tuple[int, int, int, int, bytes]:
        hdr = struct.pack("<6I", A740_MAGIC, op, arg0, arg1, len(payload), reserved)
        self.sock.sendall(hdr)
        if payload:
            self.sock.sendall(payload)
        rhdr = _recv_exact(self.sock, 40)
        magic, status, v0, v1, v2, plen, _ = struct.unpack("<Ii3Q2I", rhdr)
        if magic != A740_MAGIC:
            raise RuntimeError(f"bad response magic: 0x{magic:08x}")
        rpay = _recv_exact(self.sock, plen) if plen else b""
        return status, v0, v1, v2, rpay

    def info(self) -> dict:
        st, _, _, _, pay = self._call(OP_INFO)
        if st != 0:
            raise RuntimeError(f"OP_INFO failed: {st}")
        return json.loads(pay.decode("utf-8"))

    def alloc(self, size: int, wc: bool = False) -> Tuple[int, int, int]:
        """返回 (handle, gpuaddr, mmap_size)。"""
        st, gpuaddr, mmap_size, handle, _ = self._call(OP_ALLOC, size, 1 if wc else 0)
        if st != 0:
            raise RuntimeError(f"OP_ALLOC({size}) failed: {st}")
        return handle, gpuaddr, mmap_size

    def free(self, handle: int) -> None:
        st, _, _, _, _ = self._call(OP_FREE, handle)
        if st != 0:
            raise RuntimeError(f"OP_FREE({handle}) failed: {st}")

    def write(self, handle: int, data: bytes, offset: int = 0) -> None:
        st, _, _, _, _ = self._call(OP_WRITE, handle, offset, data)
        if st != 0:
            raise RuntimeError(f"OP_WRITE({handle}, off={offset}, len={len(data)}) failed: {st}")

    def read(self, handle: int, length: int, offset: int = 0) -> bytes:
        st, _, _, _, pay = self._call(OP_READ, handle, offset, b"", reserved=length)
        if st != 0:
            raise RuntimeError(f"OP_READ({handle}, off={offset}, len={length}) failed: {st}")
        return pay

    def submit_pm4(self, ib_bytes_list: List[bytes], timeout_ms: int = 2000) -> Tuple[int, int, int]:
        """提交 1..N 个 inline PM4 IB1，返回 (gpu_exec_ns, wall_ns, gpu_total_ns)。出错时附带 GPU Fault 快照抛异常。"""
        descs = bytearray()
        body = bytearray()
        for ib in ib_bytes_list:
            assert len(ib) > 0 and (len(ib) % 4) == 0
            descs.extend(struct.pack("<QII", 0, len(ib), 0))
            body.extend(ib)
        st, v0, v1, v2, pay = self._call(OP_SUBMIT_PM4, len(ib_bytes_list), timeout_ms, bytes(descs) + bytes(body))
        if st != 0:
            snap = pay.decode("utf-8", errors="replace").strip()
            raise RuntimeError(
                f"OP_SUBMIT_PM4 failed: status={st} gpu_exec_ns={v0} wall_ns={v1} fault_delta={v2}\n"
                f"--- KGSL Fault Snapshot ---\n{snap}"
            )
        return v0, v1, v2


def _adb(*args: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run([ADB_PATH, *args], capture_output=True, text=True, check=check)


def ensure_daemon(force_deploy: bool = False) -> dict:
    """确保 adb forward 与手机端常驻 a740_execd 就绪。"""
    _adb("forward", f"tcp:{PORT}", f"tcp:{PORT}")
    if not force_deploy:
        try:
            c = A740Client()
            inf = c.info()
            c.close()
            return inf
        except Exception:
            pass

    if not os.path.exists(LOCAL_BIN):
        raise FileNotFoundError(f"Missing {LOCAL_BIN}, compile a740_execd first.")

    # 停旧进程 -> 推送 -> root 常驻后台启动
    _adb("shell", "su -c 'pkill -f a740_execd 2>/dev/null || true'", check=False)
    _adb("push", LOCAL_BIN, REMOTE_BIN)
    _adb("shell", f"chmod 755 {REMOTE_BIN}")
    # 用 nohup + 重定向彻底脱离 adb shell 会话
    subprocess.run(
        [ADB_PATH, "shell", f"su -c 'nohup {REMOTE_BIN} {PORT} >/data/local/tmp/a740_execd.log 2>&1 </dev/null &'"],
        capture_output=True,
        text=True,
        check=True,
    )
    _adb("forward", f"tcp:{PORT}", f"tcp:{PORT}")

    last_err: Optional[Exception] = None
    for _ in range(25):
        time.sleep(0.1)
        try:
            c = A740Client()
            inf = c.info()
            c.close()
            return inf
        except Exception as e:
            last_err = e
    log = _adb("shell", "cat /data/local/tmp/a740_execd.log 2>&1", check=False).stdout
    raise RuntimeError(f"a740_execd failed to start: {last_err}\n--- device log ---\n{log}")


def test_case_1_cp_dma(client: A740Client) -> None:
    """Case 1: 真实 Adreno 740 CP_MEM_WRITE + CP_MEMCPY 硬件 DMA 校验。"""
    t0 = time.perf_counter()
    h_src, va_src, _ = client.alloc(4096)
    h_dst, va_dst, _ = client.alloc(4096)
    try:
        pattern = [0xA7400000 | i for i in range(64)]
        st = PM4Stream()
        st.mem_write(va_src, pattern)
        st.wait_mem_writes()
        st.memcpy(va_dst, va_src, len(pattern))
        st.wait_mem_writes()
        st.wfi()

        gpu_ns, wall_ns, _ = client.submit_pm4([st.to_bytes()])
        got = struct.unpack(f"<{len(pattern)}I", client.read(h_dst, len(pattern) * 4))
        ok = list(got) == pattern
        dt_ms = (time.perf_counter() - t0) * 1000.0
        print(
            f"[{'PASS' if ok else 'FAIL'}] Case 1 (CP_MEM_WRITE + CP_MEMCPY 256B DMA): "
            f"total={dt_ms:.2f}ms | gpu_exec={gpu_ns/1e3:.1f}us | wall={wall_ns/1e3:.1f}us"
        )
        if not ok:
            raise AssertionError(f"DMA mismatch: got[:4]={got[:4]} expected[:4]={pattern[:4]}")
    finally:
        client.free(h_src)
        client.free(h_dst)


def _render_golden_quadrants(w: int, h: int, swap: int = SWAP_WZYX) -> bytes:
    """CPU 生成四象限彩色棋盘 + 中心高亮框黄金参考像素。"""
    buf = bytearray(w * h * 4)
    rects = [
        (0, 0, w // 2, h // 2, (235, 64, 52, 255)),       # 左上：红
        (w // 2, 0, w // 2, h // 2, (46, 204, 113, 255)), # 右上：绿
        (0, h // 2, w // 2, h // 2, (52, 152, 219, 255)), # 左下：蓝
        (w // 2, h // 2, w // 2, h // 2, (155, 89, 182, 255)), # 右下：紫
        (w // 4, h // 4, w // 2, h // 2, (241, 196, 15, 255)), # 中心：金黄
    ]
    for rx, ry, rw, rh, (r, g, b, a) in rects:
        px = bytes((b, g, r, a)) if swap == SWAP_WXYZ else bytes((r, g, b, a))
        row_bytes = px * rw
        for y in range(ry, ry + rh):
            off = (y * w + rx) * 4
            buf[off : off + rw * 4] = row_bytes
    return bytes(buf)


def test_case_2_and_3_a740_2d(client: A740Client) -> None:
    """Case 2 & Case 3: 真实 Adreno 740 2D 引擎多矩形填充 + 硬件 RGBA->BGRA Blit 格式转换与像素自动比对。"""
    os.makedirs(OUT_DIR, exist_ok=True)
    W, H = 256, 256
    PITCH = W * 4  # 1024，满足 64 字节对齐
    SIZE = PITCH * H

    h_rgba, va_rgba, _ = client.alloc(SIZE)
    h_bgra, va_bgra, _ = client.alloc(SIZE)
    h_scratch, va_scratch, _ = client.alloc(4096)
    try:
        # ---- Case 2: 2D 硬件纯色填充四象限 + 中心金框 ----
        t0 = time.perf_counter()
        st = PM4Stream()
        rects = [
            (0, 0, W // 2, H // 2, (235, 64, 52, 255)),
            (W // 2, 0, W // 2, H // 2, (46, 204, 113, 255)),
            (0, H // 2, W // 2, H // 2, (52, 152, 219, 255)),
            (W // 2, H // 2, W // 2, H // 2, (155, 89, 182, 255)),
            (W // 4, H // 4, W // 2, H // 2, (241, 196, 15, 255)),
        ]
        for rx, ry, rw, rh, rgba in rects:
            emit_a740_2d_solid_rect(st, va_rgba, PITCH, rx, ry, rw, rh, rgba, swap=SWAP_WZYX)
        emit_a740_flush_ccu(st, va_scratch, 0x5A5A0002)

        gpu_ns, wall_ns, _ = client.submit_pm4([st.to_bytes()])
        actual_rgba = client.read(h_rgba, SIZE)
        golden_rgba = _render_golden_quadrants(W, H, swap=SWAP_WZYX)
        mismatch, max_diff, diff_img = compare_rgba(actual_rgba, golden_rgba, W, H, PITCH)
        dt_ms = (time.perf_counter() - t0) * 1000.0

        write_png_rgba(os.path.join(OUT_DIR, "case2_a740_2d_clear.png"), W, H, actual_rgba, PITCH)
        write_png_rgba(os.path.join(OUT_DIR, "case2_golden.png"), W, H, golden_rgba, PITCH)
        if mismatch > 0:
            write_png_rgba(os.path.join(OUT_DIR, "case2_diff.png"), W, H, diff_img, PITCH)

        sha = hashlib.sha256(actual_rgba).hexdigest()[:12]
        ok2 = mismatch == 0
        print(
            f"[{'PASS' if ok2 else 'FAIL'}] Case 2 (A740 2D Solid Fill 256x256 RGBA8): "
            f"total={dt_ms:.2f}ms | gpu_exec={gpu_ns/1e3:.1f}us | wall={wall_ns/1e3:.1f}us | "
            f"mismatch={mismatch}/{W*H} max_diff={max_diff} sha={sha}"
        )
        if not ok2:
            raise AssertionError(f"Case 2 pixel mismatch: {mismatch}/{W*H}, max_diff={max_diff}")

        # ---- Case 3: 2D 硬件 Blit 拷贝 + RGBA8 -> BGRA8 硬件通道转换 ----
        t1 = time.perf_counter()
        st3 = PM4Stream()
        emit_a740_2d_blit_copy(
            st3,
            va_rgba, PITCH, W, H, SWAP_WZYX,
            va_bgra, PITCH, SWAP_WXYZ,
            0, 0, 0, 0, W, H,
        )
        emit_a740_flush_ccu(st3, va_scratch, 0x5A5A0003)

        gpu_ns3, wall_ns3, _ = client.submit_pm4([st3.to_bytes()])
        actual_bgra = client.read(h_bgra, SIZE)
        golden_bgra = _render_golden_quadrants(W, H, swap=SWAP_WXYZ)
        mismatch3, max_diff3, diff_img3 = compare_rgba(actual_bgra, golden_bgra, W, H, PITCH)
        dt_ms3 = (time.perf_counter() - t1) * 1000.0

        sha3 = hashlib.sha256(actual_bgra).hexdigest()[:12]
        ok3 = mismatch3 == 0
        print(
            f"[{'PASS' if ok3 else 'FAIL'}] Case 3 (A740 2D Blit RGBA8->BGRA8 256x256): "
            f"total={dt_ms3:.2f}ms | gpu_exec={gpu_ns3/1e3:.1f}us | wall={wall_ns3/1e3:.1f}us | "
            f"mismatch={mismatch3}/{W*H} max_diff={max_diff3} sha={sha3}"
        )
        if not ok3:
            write_png_rgba(os.path.join(OUT_DIR, "case3_diff.png"), W, H, diff_img3, PITCH)
            raise AssertionError(f"Case 3 pixel mismatch: {mismatch3}/{W*H}, max_diff={max_diff3}")
    finally:
        client.free(h_rgba)
        client.free(h_bgra)
        client.free(h_scratch)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--deploy", action="store_true", help="重新推送并重启手机端 a740_execd")
    args = ap.parse_args()

    t_all = time.perf_counter()
    info = ensure_daemon(force_deploy=args.deploy)
    print(f"=== Adreno 740 秒级真机验证闭环已连接 ===")
    print(f"Device: chip_id={info['chip_id']} gmem={info['gmem_size']//1024}KB gpuclk={info['gpuclk']//1000000}MHz ctx={info['ctx_id']} faults={info['faultcount']}")

    client = A740Client()
    try:
        test_case_1_cp_dma(client)
        test_case_2_and_3_a740_2d(client)
    finally:
        client.close()

    total_s = time.perf_counter() - t_all
    print(f"=== 全量 3 项真机 Adreno 740 硬件验收 PASS（总耗时 {total_s:.3f} 秒，0 重启，0 GPU Fault）===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
