#!/usr/bin/env python3
"""
pm4_a740.py - Adreno 740 (A7xx) 裸机 PM4 命令流编码器、A740 2D 引擎封装与 PNG/像素比对工具
所有寄存器偏移与位域均直接对齐 Mesa 25.0.7 (build-turnip) 生成的 a6xx.xml.h / adreno_pm4.xml.h。
"""
import struct
import zlib
from typing import List, Tuple

# ---- PM4 Opcode (adreno_pm4.xml.h) ----
CP_NOP              = 0x10
CP_WAIT_MEM_WRITES  = 0x12
CP_WAIT_FOR_ME      = 0x13
CP_WAIT_FOR_IDLE    = 0x26
CP_BLIT             = 0x2C
CP_WAIT_REG_MEM     = 0x3C
CP_MEM_WRITE        = 0x3D
CP_INDIRECT_BUFFER  = 0x3F
CP_EVENT_WRITE7     = 0x46
CP_SET_MARKER       = 0x65
CP_MEMCPY           = 0x75

# ---- A7xx 事件类型 ----
EV_CACHE_FLUSH_TS          = 4
EV_PC_CCU_INVALIDATE_COLOR = 25
EV_PC_CCU_FLUSH_COLOR_TS   = 29
EV_RB_DONE_TS              = 22

# ---- A740 2D 引擎寄存器 (a6xx.xml.h, 精确区分 A7XX 偏移) ----
REG_A6XX_GRAS_2D_BLIT_CNTL   = 0x8400
REG_A6XX_GRAS_2D_SRC_TL_X    = 0x8401
REG_A6XX_GRAS_2D_SRC_BR_X    = 0x8402
REG_A6XX_GRAS_2D_SRC_TL_Y    = 0x8403
REG_A6XX_GRAS_2D_SRC_BR_Y    = 0x8404
REG_A6XX_GRAS_2D_DST_TL      = 0x8405
REG_A6XX_GRAS_2D_DST_BR      = 0x8406

REG_A6XX_RB_2D_BLIT_CNTL     = 0x8C00
REG_A6XX_RB_2D_UNKNOWN_8C01  = 0x8C01
REG_A6XX_RB_2D_DST_INFO      = 0x8C17
REG_A6XX_RB_2D_DST           = 0x8C18
REG_A6XX_RB_2D_DST_PITCH     = 0x8C1A
REG_A6XX_RB_2D_DST_FLAGS     = 0x8C20
REG_A6XX_RB_2D_SRC_SOLID_C0  = 0x8C2C

REG_A7XX_RB_CCU_CNTL         = 0x8E07
REG_A7XX_SP_2D_DST_FORMAT    = 0xA9BF
REG_A7XX_SP_PS_2D_SRC_INFO   = 0xB2C0
REG_A7XX_SP_PS_2D_SRC_FLAGS  = 0xB2CA
REG_A7XX_TPL1_2D_SRC_CNTL    = 0xB2D2

# ---- A6xx/A7xx 像素格式与通道序 (a6xx.xml.h) ----
FMT6_8_8_8_8_UNORM = 48
TILE6_LINEAR       = 0
R2D_UNORM8         = 16
A6XX_TEX_2D        = 1

# a3xx_color_swap: WZYX=0 (RGBA8), WXYZ=1 (BGRA8), ZYXW=2 (ABGR8), XYZW=3 (ARGB8)
SWAP_WZYX = 0  # 内存中字节顺序 R, G, B, A
SWAP_WXYZ = 1  # 内存中字节顺序 B, G, R, A


def _odd_parity(v: int) -> int:
    return (bin(v & 0xFFFFFFFF).count("1") ^ 1) & 1


def pm4_type4(reg: int, count: int) -> int:
    """编码 A6xx/A7xx Type-4 寄存器写包头（带奇校验）。"""
    assert 0 <= count <= 0x7F
    assert 0 <= reg <= 0x3FFFF
    return (
        (4 << 28)
        | (_odd_parity(reg) << 27)
        | ((reg & 0x3FFFF) << 8)
        | (_odd_parity(count) << 7)
        | (count & 0x7F)
    )


def pm4_type7(opcode: int, count: int) -> int:
    """编码 A6xx/A7xx Type-7 命令包头（带奇校验）。"""
    assert 0 <= opcode <= 0x7F
    assert 0 <= count <= 0x3FFF
    return (
        (7 << 28)
        | (_odd_parity(opcode) << 23)
        | ((opcode & 0x7F) << 16)
        | (_odd_parity(count) << 15)
        | (count & 0x3FFF)
    )


class PM4Stream:
    """轻量 Adreno 740 PM4 命令流构造器。"""

    def __init__(self) -> None:
        self.words: List[int] = []

    def emit(self, *vals: int) -> "PM4Stream":
        for v in vals:
            self.words.append(v & 0xFFFFFFFF)
        return self

    def pkt4(self, reg: int, values: List[int]) -> "PM4Stream":
        i = 0
        n = len(values)
        while i < n:
            chunk = min(n - i, 0x7F)
            self.words.append(pm4_type4(reg + i, chunk))
            for v in values[i : i + chunk]:
                self.words.append(v & 0xFFFFFFFF)
            i += chunk
        return self

    def reg(self, reg: int, val: int) -> "PM4Stream":
        return self.pkt4(reg, [val])

    def pkt7(self, opcode: int, payload: List[int]) -> "PM4Stream":
        self.words.append(pm4_type7(opcode, len(payload)))
        for v in payload:
            self.words.append(v & 0xFFFFFFFF)
        return self

    def nop(self, count: int = 0) -> "PM4Stream":
        return self.pkt7(CP_NOP, [0] * count)

    def wfi(self) -> "PM4Stream":
        return self.pkt7(CP_WAIT_FOR_IDLE, [])

    def wait_mem_writes(self) -> "PM4Stream":
        return self.pkt7(CP_WAIT_MEM_WRITES, [])

    def wait_for_me(self) -> "PM4Stream":
        return self.pkt7(CP_WAIT_FOR_ME, [])

    def mem_write(self, addr: int, dwords: List[int]) -> "PM4Stream":
        payload = [addr & 0xFFFFFFFF, (addr >> 32) & 0xFFFFFFFF] + [d & 0xFFFFFFFF for d in dwords]
        return self.pkt7(CP_MEM_WRITE, payload)

    def memcpy(self, dst_addr: int, src_addr: int, num_dwords: int) -> "PM4Stream":
        return self.pkt7(
            CP_MEMCPY,
            [
                num_dwords & 0xFFFFFFFF,
                src_addr & 0xFFFFFFFF,
                (src_addr >> 32) & 0xFFFFFFFF,
                dst_addr & 0xFFFFFFFF,
                (dst_addr >> 32) & 0xFFFFFFFF,
            ],
        )

    def event_write7(self, event: int) -> "PM4Stream":
        """不带内存回写的 A7xx 事件触发（如 PC_CCU_FLUSH_COLOR_TS / PC_CCU_INVALIDATE_COLOR）。"""
        return self.pkt7(CP_EVENT_WRITE7, [event & 0xFF])

    def event_write7_mem(self, event: int, addr: int, val0: int, val1: int = 0) -> "PM4Stream":
        """带内存写回的 A7xx 事件（WRITE_ENABLED=bit27, EV_DST_RAM=0）。"""
        w0 = (event & 0xFF) | (1 << 27)
        return self.pkt7(
            CP_EVENT_WRITE7,
            [
                w0,
                addr & 0xFFFFFFFF,
                (addr >> 32) & 0xFFFFFFFF,
                val0 & 0xFFFFFFFF,
                val1 & 0xFFFFFFFF,
            ],
        )

    def wait_reg_mem_eq(self, addr: int, ref: int, mask: int = 0xFFFFFFFF) -> "PM4Stream":
        """CP_WAIT_REG_MEM: WRITE_EQ(3) | POLL_MEMORY(1<<4) => w0 = 0x13。"""
        return self.pkt7(
            CP_WAIT_REG_MEM,
            [
                0x13,
                addr & 0xFFFFFFFF,
                (addr >> 32) & 0xFFFFFFFF,
                ref & 0xFFFFFFFF,
                mask & 0xFFFFFFFF,
                0x10,
            ],
        )

    def to_bytes(self) -> bytes:
        return struct.pack(f"<{len(self.words)}I", *self.words)


# ---- A740 2D 引擎寄存器位域编码 ----
def _reg_xy(x: int, y: int) -> int:
    return (x & 0x3FFF) | ((y & 0x3FFF) << 16)


def _rb_2d_blit_cntl(fmt: int, ifmt: int, solid: bool) -> int:
    # A6XX_RB_2D_BLIT_CNTL: SOLID_COLOR=bit7, COLOR_FORMAT=bits8..15, MASK=bits20..23, IFMT=bits24..28
    v = ((fmt & 0xFF) << 8) | (0xF << 20) | ((ifmt & 0x1F) << 24)
    if solid:
        v |= (1 << 7)
    return v


def _sp_2d_dst_format(fmt: int) -> int:
    # A7XX_SP_2D_DST_FORMAT: COLOR_FORMAT=bits3..10, SRGB=bit11, MASK=bits12..15
    return ((fmt & 0xFF) << 3) | (0xF << 12)


def _rb_2d_dst_info(fmt: int, tile_mode: int, swap: int) -> int:
    # COLOR_FORMAT=bits0..7, TILE_MODE=bits8..9, COLOR_SWAP=bits10..11
    return (fmt & 0xFF) | ((tile_mode & 0x3) << 8) | ((swap & 0x3) << 10)


def _sp_ps_2d_src_info(fmt: int, tile_mode: int, swap: int) -> int:
    # COLOR_FORMAT=bits0..7, TILE_MODE=bits8..9, COLOR_SWAP=bits10..11, UNK20=bit20, UNK22=bit22
    return (fmt & 0xFF) | ((tile_mode & 0x3) << 8) | ((swap & 0x3) << 10) | (1 << 20) | (1 << 22)


def _sp_ps_2d_src_size(width: int, height: int) -> int:
    return ((width - 1) & 0x7FFF) | (((height - 1) & 0x7FFF) << 15)


def emit_a740_2d_solid_rect(
    st: PM4Stream,
    dst_addr: int,
    pitch: int,
    x: int,
    y: int,
    w: int,
    h: int,
    rgba: Tuple[int, int, int, int],
    swap: int = SWAP_WZYX,
) -> None:
    """用 Adreno 740 硬件 2D 引擎向指定线性 RGBA8/BGRA8 缓冲绘制纯色矩形。"""
    assert (dst_addr & 63) == 0, "dst_addr must be 64-byte aligned"
    assert (pitch & 63) == 0, "pitch must be 64-byte aligned"
    blit_cntl = _rb_2d_blit_cntl(FMT6_8_8_8_8_UNORM, R2D_UNORM8, solid=True)
    st.reg(REG_A6XX_RB_2D_UNKNOWN_8C01, 0)
    st.reg(REG_A6XX_RB_2D_BLIT_CNTL, blit_cntl)
    st.reg(REG_A6XX_GRAS_2D_BLIT_CNTL, blit_cntl)
    st.reg(REG_A7XX_TPL1_2D_SRC_CNTL, A6XX_TEX_2D << 29)
    st.reg(REG_A7XX_SP_2D_DST_FORMAT, _sp_2d_dst_format(FMT6_8_8_8_8_UNORM))
    st.pkt4(REG_A6XX_GRAS_2D_DST_TL, [_reg_xy(x, y), _reg_xy(x + w - 1, y + h - 1)])
    # R2D_UNORM8 固定通道顺序 C0=R, C1=G, C2=B, C3=A（硬件按 DST_INFO.COLOR_SWAP 自动排布内存）
    st.pkt4(REG_A6XX_RB_2D_SRC_SOLID_C0, [rgba[0] & 0xFF, rgba[1] & 0xFF, rgba[2] & 0xFF, rgba[3] & 0xFF])
    st.pkt4(
        REG_A6XX_RB_2D_DST_INFO,
        [
            _rb_2d_dst_info(FMT6_8_8_8_8_UNORM, TILE6_LINEAR, swap),
            dst_addr & 0xFFFFFFFF,
            (dst_addr >> 32) & 0xFFFFFFFF,
            (pitch >> 6) & 0xFFFF,
        ],
    )
    st.pkt4(REG_A6XX_RB_2D_DST_FLAGS, [0, 0, 0])
    st.pkt7(CP_BLIT, [1])  # BLIT_OP_SCALE = 1


def emit_a740_2d_blit_copy(
    st: PM4Stream,
    src_addr: int,
    src_pitch: int,
    src_w: int,
    src_h: int,
    src_swap: int,
    dst_addr: int,
    dst_pitch: int,
    dst_swap: int,
    sx: int,
    sy: int,
    dx: int,
    dy: int,
    w: int,
    h: int,
) -> None:
    """用 Adreno 740 硬件 2D 引擎执行矩形纹理拷贝（支持硬件 RGBA<->BGRA 零拷贝通道变换）。"""
    assert (src_addr & 63) == 0 and (src_pitch & 63) == 0
    assert (dst_addr & 63) == 0 and (dst_pitch & 63) == 0
    blit_cntl = _rb_2d_blit_cntl(FMT6_8_8_8_8_UNORM, R2D_UNORM8, solid=False)
    st.reg(REG_A6XX_RB_2D_UNKNOWN_8C01, 0)
    st.reg(REG_A6XX_RB_2D_BLIT_CNTL, blit_cntl)
    st.reg(REG_A6XX_GRAS_2D_BLIT_CNTL, blit_cntl)
    st.reg(REG_A7XX_TPL1_2D_SRC_CNTL, A6XX_TEX_2D << 29)
    st.reg(REG_A7XX_SP_2D_DST_FORMAT, _sp_2d_dst_format(FMT6_8_8_8_8_UNORM))
    st.pkt4(
        REG_A6XX_GRAS_2D_SRC_TL_X,
        [
            (sx & 0x1FFFF) << 8,
            ((sx + w - 1) & 0x1FFFF) << 8,
            (sy & 0x1FFFF) << 8,
            ((sy + h - 1) & 0x1FFFF) << 8,
            _reg_xy(dx, dy),
            _reg_xy(dx + w - 1, dy + h - 1),
        ],
    )
    st.pkt4(
        REG_A7XX_SP_PS_2D_SRC_INFO,
        [
            _sp_ps_2d_src_info(FMT6_8_8_8_8_UNORM, TILE6_LINEAR, src_swap),
            _sp_ps_2d_src_size(src_w, src_h),
            src_addr & 0xFFFFFFFF,
            (src_addr >> 32) & 0xFFFFFFFF,
            ((src_pitch >> 6) & 0xFFFF) << 9,
        ],
    )
    st.pkt4(REG_A7XX_SP_PS_2D_SRC_FLAGS, [0, 0, 0])
    st.pkt4(
        REG_A6XX_RB_2D_DST_INFO,
        [
            _rb_2d_dst_info(FMT6_8_8_8_8_UNORM, TILE6_LINEAR, dst_swap),
            dst_addr & 0xFFFFFFFF,
            (dst_addr >> 32) & 0xFFFFFFFF,
            (dst_pitch >> 6) & 0xFFFF,
        ],
    )
    st.pkt4(REG_A6XX_RB_2D_DST_FLAGS, [0, 0, 0])
    st.pkt7(CP_BLIT, [1])


def emit_a740_flush_ccu(st: PM4Stream, scratch_addr: int, marker: int = 0x5A5A0001) -> None:
    """刷洗 Adreno 740 颜色 CCU 缓存到主存并等待落盘，保证 CPU 回读像素 100% 完整。"""
    st.event_write7_mem(EV_PC_CCU_FLUSH_COLOR_TS, scratch_addr, marker)
    st.wait_reg_mem_eq(scratch_addr, marker)
    st.event_write7(EV_PC_CCU_INVALIDATE_COLOR)
    st.event_write7_mem(EV_CACHE_FLUSH_TS, scratch_addr + 8, marker + 1)
    st.wait_reg_mem_eq(scratch_addr + 8, marker + 1)
    st.wait_mem_writes()
    st.wfi()


# ---- 零依赖 PNG 导出与逐像素自动比对 ----
def write_png_rgba(path: str, width: int, height: int, rgba_bytes: bytes, stride: int = 0) -> None:
    if stride == 0:
        stride = width * 4
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # Filter type 0 (None)
        row_start = y * stride
        raw.extend(rgba_bytes[row_start : row_start + width * 4])

    def _chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + _chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def compare_rgba(actual: bytes, golden: bytes, width: int, height: int, stride: int = 0) -> Tuple[int, int, bytes]:
    """逐像素比对 RGBA 图像，返回 (mismatch_pixels, max_channel_diff, diff_rgba_bytes)。"""
    if stride == 0:
        stride = width * 4
    mismatch = 0
    max_diff = 0
    diff = bytearray(width * height * 4)
    for y in range(height):
        off = y * stride
        doff = y * width * 4
        for x in range(width):
            p = off + x * 4
            dp = doff + x * 4
            dr = abs(actual[p] - golden[p])
            dg = abs(actual[p + 1] - golden[p + 1])
            db = abs(actual[p + 2] - golden[p + 2])
            da = abs(actual[p + 3] - golden[p + 3])
            m = max(dr, dg, db, da)
            if m > 0:
                mismatch += 1
                if m > max_diff:
                    max_diff = m
                # 差异高亮放大 8 倍（洋红/亮白方便肉眼定位）
                diff[dp] = min(255, max(80, dr * 8))
                diff[dp + 1] = min(255, dg * 8)
                diff[dp + 2] = min(255, max(80, db * 8))
                diff[dp + 3] = 255
            else:
                diff[dp] = 0
                diff[dp + 1] = 0
                diff[dp + 2] = 0
                diff[dp + 3] = 255
    return mismatch, max_diff, bytes(diff)
