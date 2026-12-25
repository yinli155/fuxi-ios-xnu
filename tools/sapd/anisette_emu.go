// Pure-Go Unicorn x86-64 ELF64 emulator and Android Bionic shim for Apple's libCoreADI.so + libstoreservicescore.so.
package main

import (
	"bytes"
	"context"
	"crypto/rand"
	"debug/elf"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"log"
	"math"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/majd/ipatool/v2/internal/sap/unicorn"
)

const (
	adiGuestTimeout = time.Minute

	adiReturnAddr = uint64(0x0000000100000000)
	adiLibBase0   = uint64(0x0000100000000000)
	adiLibStride  = uint64(0x0000000010000000)
	adiShimBase   = uint64(0x0000200000000000)
	adiShimCodeSz = uint64(0x0000000000080000)
	adiShimTotal  = uint64(0x0000000000100000)
	adiShimSlot   = uint64(16)
	adiScratchB   = uint64(0x0000300000000000)
	adiScratchSz  = uint64(8 << 20)
	adiHeapBase   = uint64(0x0000400000000000)
	adiHeapSize   = uint64(32 << 20)
	adiStackBase  = uint64(0x0000500000000000)
	adiStackSize  = uint64(4 << 20)
	adiStackEnd   = adiStackBase + adiStackSize
	adiTLSBase    = uint64(0x0000600000000000)
	adiTLSSize    = uint64(0x10000)
	adiPageSize   = uint64(0x1000)

	// Verified from Unicorn 2.1.4 include/unicorn/x86.h
	ucX86RegFSBase = 250
	ucX86RegGSBase = 251

	// Linux x86_64 open(2) flags
	linuxOAccMode = 0x3
	linuxORdOnly  = 0x0
	linuxOWrOnly  = 0x1
	linuxORdWr    = 0x2
	linuxOCreat   = 0x40
	linuxOExcl    = 0x80
	linuxOTrunc   = 0x200
	linuxOAppend  = 0x400

	// Linux x86_64 errno values
	linuxENOENT  = 2
	linuxEIO     = 5
	linuxEBADF   = 9
	linuxEACCES  = 13
	linuxEEXIST  = 17
	linuxENOTDIR = 20
	linuxEISDIR  = 21
	linuxEINVAL  = 22

	// Linux x86_64 relocation types
	rX8664_64       = 1
	rX8664GlobDat   = 6
	rX8664JumpSlot  = 7
	rX8664Relative  = 8
)

type loadedELF struct {
	path    string
	base    uint64
	size    uint64
	exports map[string]uint64
}

type adiAlloc struct {
	size     uint64
	reserved uint64
}

type adiFreeBlk struct {
	addr uint64
	size uint64
}

type adiShimEntry struct {
	name string
	fn   func() error
}

type adiEntryPoints struct {
	loadLibraryWithPath uint64 // kq56gsgHG6
	setAndroidID        uint64 // Sph98paBcz
	setProvisioningPath uint64 // nf92ngaK92
	provisioningErase   uint64 // p435tmhbla
	synchronize         uint64 // tn46gtiuhw
	provisioningDestroy uint64 // fy34trz2st
	provisioningEnd     uint64 // uv5t6nhkui
	provisioningStart   uint64 // rsegvyrt87
	getLoginCode        uint64 // aslgmuibau
	dispose             uint64 // jk24uiwqrg
	otpRequest          uint64 // qi864985u0
}

type ADIEmu struct {
	mu            sync.Mutex
	engine        *unicorn.Engine
	hook          *unicorn.Hook
	libDir        string
	nextLibBase   uint64
	nextHandle    uint64
	libs          map[uint64]*loadedELF
	entries       map[uint64]adiShimEntry
	symbols       map[string]uint64
	codeCursor    uint64
	dataCursor    uint64
	errnoAddr     uint64
	scratchCursor uint64
	heapCursor    uint64
	allocs        map[uint64]adiAlloc
	freeBlks      []adiFreeBlk
	fds           map[int]*os.File
	nextFD        int
	fault         error
	entry         adiEntryPoints
	closed        bool
}

func NewADIEmu(ctx context.Context, libDir string) (*ADIEmu, error) {
	sscPath := filepath.Join(libDir, "libstoreservicescore.so")
	if _, err := os.Stat(sscPath); err != nil {
		return nil, fmt.Errorf("missing %s: %w", sscPath, err)
	}
	corePath := filepath.Join(libDir, "libCoreADI.so")
	if _, err := os.Stat(corePath); err != nil {
		return nil, fmt.Errorf("missing %s: %w", corePath, err)
	}

	eng, err := unicorn.New(ctx)
	if err != nil {
		return nil, fmt.Errorf("create unicorn engine for ADI: %w", err)
	}

	e := &ADIEmu{
		engine:      eng,
		libDir:      libDir,
		nextLibBase: adiLibBase0,
		nextHandle:  0x1001,
		libs:        make(map[uint64]*loadedELF),
		entries:     make(map[uint64]adiShimEntry),
		symbols:     make(map[string]uint64),
		codeCursor:  adiShimBase,
		dataCursor:  adiShimBase + adiShimCodeSz,
		allocs:      make(map[uint64]adiAlloc),
		fds:         make(map[int]*os.File),
		nextFD:      100,
	}

	ready := false
	defer func() {
		if !ready {
			_ = e.Close()
		}
	}()

	for _, reg := range []struct {
		addr uint64
		size uint64
	}{
		{adiReturnAddr, adiPageSize},
		{adiShimBase, adiShimTotal},
		{adiScratchB, adiScratchSz},
		{adiHeapBase, adiHeapSize},
		{adiStackBase, adiStackSize},
		{adiTLSBase, adiTLSSize},
	} {
		if err := eng.MemMap(reg.addr, reg.size); err != nil {
			return nil, fmt.Errorf("map ADI region %#x (%#x): %w", reg.addr, reg.size, err)
		}
	}

	if err := eng.MemWrite(adiReturnAddr, []byte{0xF4}); err != nil {
		return nil, fmt.Errorf("write ADI return HLT: %w", err)
	}

	// Setup TLS / FS_BASE with non-zero stack canary at fs:[0x28].
	var canary [8]byte
	_, _ = rand.Read(canary[:])
	canary[0] |= 0x01
	if err := eng.MemWrite(adiTLSBase+0x28, canary[:]); err != nil {
		return nil, fmt.Errorf("write stack canary: %w", err)
	}
	if err := eng.RegWrite(ucX86RegFSBase, adiTLSBase); err != nil {
		return nil, fmt.Errorf("set FS_BASE: %w", err)
	}
	if err := eng.RegWrite(ucX86RegGSBase, adiTLSBase); err != nil {
		return nil, fmt.Errorf("set GS_BASE: %w", err)
	}

	if err := e.registerShims(); err != nil {
		return nil, err
	}

	e.hook, err = eng.AddCodeHook(adiShimBase, adiShimBase+adiShimCodeSz-1, e.dispatchShim)
	if err != nil {
		return nil, fmt.Errorf("register ADI shim hook: %w", err)
	}

	ssc, err := e.loadELF(sscPath)
	if err != nil {
		return nil, fmt.Errorf("load libstoreservicescore.so: %w", err)
	}

	resolveExport := func(name string) (uint64, error) {
		addr, ok := ssc.exports[name]
		if !ok || addr == 0 {
			return 0, fmt.Errorf("libstoreservicescore.so missing export %s", name)
		}
		return addr, nil
	}

	if e.entry.loadLibraryWithPath, err = resolveExport("kq56gsgHG6"); err != nil {
		return nil, err
	}
	if e.entry.setAndroidID, err = resolveExport("Sph98paBcz"); err != nil {
		return nil, err
	}
	if e.entry.setProvisioningPath, err = resolveExport("nf92ngaK92"); err != nil {
		return nil, err
	}
	if e.entry.provisioningErase, err = resolveExport("p435tmhbla"); err != nil {
		return nil, err
	}
	if e.entry.synchronize, err = resolveExport("tn46gtiuhw"); err != nil {
		return nil, err
	}
	if e.entry.provisioningDestroy, err = resolveExport("fy34trz2st"); err != nil {
		return nil, err
	}
	if e.entry.provisioningEnd, err = resolveExport("uv5t6nhkui"); err != nil {
		return nil, err
	}
	if e.entry.provisioningStart, err = resolveExport("rsegvyrt87"); err != nil {
		return nil, err
	}
	if e.entry.getLoginCode, err = resolveExport("aslgmuibau"); err != nil {
		return nil, err
	}
	if e.entry.dispose, err = resolveExport("jk24uiwqrg"); err != nil {
		return nil, err
	}
	if e.entry.otpRequest, err = resolveExport("qi864985u0"); err != nil {
		return nil, err
	}

	// Call ADILoadLibraryWithPath(libDir) so libstoreservicescore.so dlopens libCoreADI.so.
	if err := e.LoadLibraryWithPath(libDir); err != nil {
		return nil, fmt.Errorf("ADILoadLibraryWithPath(%s): %w", libDir, err)
	}

	ready = true
	return e, nil
}

func (e *ADIEmu) Close() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.closed {
		return nil
	}
	e.closed = true
	for fd, f := range e.fds {
		_ = f.Close()
		delete(e.fds, fd)
	}
	var errs []error
	if e.hook != nil {
		errs = append(errs, e.hook.Close())
		e.hook = nil
	}
	if e.engine != nil {
		errs = append(errs, e.engine.Close())
		e.engine = nil
	}
	return errors.Join(errs...)
}

func adiAlignUp(v, a uint64) uint64 {
	return (v + a - 1) &^ (a - 1)
}

func adiAlignDown(v, a uint64) uint64 {
	return v &^ (a - 1)
}

func (e *ADIEmu) loadELF(path string) (*loadedELF, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	f, err := elf.NewFile(bytes.NewReader(raw))
	if err != nil {
		return nil, fmt.Errorf("parse ELF %s: %w", path, err)
	}
	defer f.Close()

	if f.Class != elf.ELFCLASS64 || f.Machine != elf.EM_X86_64 {
		return nil, fmt.Errorf("unsupported ELF %s: class=%v machine=%v", path, f.Class, f.Machine)
	}

	minVaddr := uint64(math.MaxUint64)
	maxVaddr := uint64(0)
	for _, p := range f.Progs {
		if p.Type != elf.PT_LOAD {
			continue
		}
		if p.Vaddr < minVaddr {
			minVaddr = p.Vaddr
		}
		if p.Vaddr+p.Memsz > maxVaddr {
			maxVaddr = p.Vaddr + p.Memsz
		}
	}
	if minVaddr >= maxVaddr {
		return nil, fmt.Errorf("ELF %s has no PT_LOAD segments", path)
	}

	alignedMin := adiAlignDown(minVaddr, adiPageSize)
	alignedMax := adiAlignUp(maxVaddr, adiPageSize)
	mapSize := alignedMax - alignedMin
	base := e.nextLibBase
	e.nextLibBase += adiAlignUp(mapSize+adiPageSize, adiLibStride)

	if err := e.engine.MemMap(base, mapSize); err != nil {
		return nil, fmt.Errorf("map ELF %s at %#x (%#x): %w", path, base, mapSize, err)
	}

	for _, p := range f.Progs {
		if p.Type != elf.PT_LOAD || p.Filesz == 0 {
			continue
		}
		if p.Off+p.Filesz > uint64(len(raw)) {
			return nil, fmt.Errorf("segment out of bounds in %s", path)
		}
		dst := base + (p.Vaddr - alignedMin)
		if err := e.engine.MemWrite(dst, raw[p.Off:p.Off+p.Filesz]); err != nil {
			return nil, fmt.Errorf("write ELF segment %#x: %w", dst, err)
		}
	}

	loadBias := base - alignedMin

	// Parse dynamic symbol table manually to preserve exact 1-based symbol indices (index 0 = STN_UNDEF).
	dynsymSec := f.SectionByType(elf.SHT_DYNSYM)
	if dynsymSec == nil {
		return nil, fmt.Errorf("ELF %s missing SHT_DYNSYM", path)
	}
	dynstrSec := f.Sections[dynsymSec.Link]
	dynstrData, err := dynstrSec.Data()
	if err != nil {
		return nil, fmt.Errorf("read dynstr: %w", err)
	}
	dynsymData, err := dynsymSec.Data()
	if err != nil {
		return nil, fmt.Errorf("read dynsym: %w", err)
	}

	const symEntSize = 24
	numSyms := len(dynsymData) / symEntSize
	type dynSym struct {
		name  string
		shndx uint16
		value uint64
	}
	syms := make([]dynSym, numSyms)
	exports := make(map[string]uint64, numSyms)

	readStr := func(off uint32) string {
		if int(off) >= len(dynstrData) {
			return ""
		}
		end := bytes.IndexByte(dynstrData[off:], 0)
		if end < 0 {
			return string(dynstrData[off:])
		}
		return string(dynstrData[off : int(off)+end])
	}

	for i := 0; i < numSyms; i++ {
		off := i * symEntSize
		stName := binary.LittleEndian.Uint32(dynsymData[off : off+4])
		stShndx := binary.LittleEndian.Uint16(dynsymData[off+6 : off+8])
		stValue := binary.LittleEndian.Uint64(dynsymData[off+8 : off+16])
		name := readStr(stName)
		syms[i] = dynSym{name: name, shndx: stShndx, value: stValue}
		if stShndx != uint16(elf.SHN_UNDEF) && name != "" && stValue != 0 {
			exports[name] = loadBias + stValue
		}
	}

	// Process all SHT_RELA sections (.rela.dyn and .rela.plt).
	for _, sec := range f.Sections {
		if sec.Type != elf.SHT_RELA {
			continue
		}
		relaData, err := sec.Data()
		if err != nil {
			return nil, fmt.Errorf("read rela %s: %w", sec.Name, err)
		}
		const relaEntSize = 24
		count := len(relaData) / relaEntSize
		for i := 0; i < count; i++ {
			off := i * relaEntSize
			rOffset := binary.LittleEndian.Uint64(relaData[off : off+8])
			rInfo := binary.LittleEndian.Uint64(relaData[off+8 : off+16])
			rAddend := int64(binary.LittleEndian.Uint64(relaData[off+16 : off+24]))

			rType := uint32(rInfo & 0xffffffff)
			rSym := uint32(rInfo >> 32)
			targetAddr := loadBias + rOffset

			var val uint64
			switch rType {
			case rX8664Relative:
				val = uint64(int64(loadBias) + rAddend)
			case rX8664_64, rX8664GlobDat, rX8664JumpSlot:
				if int(rSym) >= len(syms) {
					return nil, fmt.Errorf("reloc sym index %d out of range in %s", rSym, path)
				}
				sym := syms[rSym]
				var symAddr uint64
				if sym.shndx != uint16(elf.SHN_UNDEF) && sym.value != 0 {
					symAddr = loadBias + sym.value
				} else {
					symAddr, err = e.resolveSymbol(sym.name)
					if err != nil {
						return nil, err
					}
				}
				if rType == rX8664JumpSlot {
					val = symAddr
				} else {
					val = uint64(int64(symAddr) + rAddend)
				}
			default:
				return nil, fmt.Errorf("unsupported x86_64 relocation type %d in %s", rType, path)
			}

			if err := e.writeUint64(targetAddr, val); err != nil {
				return nil, fmt.Errorf("apply reloc at %#x: %w", targetAddr, err)
			}
		}
	}

	lib := &loadedELF{
		path:    path,
		base:    base,
		size:    mapSize,
		exports: exports,
	}
	log.Printf("anisette: loaded ELF %s at %#x (%d KB, %d exports)", filepath.Base(path), base, mapSize/1024, len(exports))
	return lib, nil
}

func (e *ADIEmu) addShim(name string, fn func() error) (uint64, error) {
	if addr, ok := e.symbols[name]; ok {
		return addr, nil
	}
	if e.codeCursor+adiShimSlot > adiShimBase+adiShimCodeSz {
		return 0, errors.New("ADI shim code area exhausted")
	}
	addr := e.codeCursor
	e.codeCursor += adiShimSlot
	if err := e.engine.MemWrite(addr, []byte{0xC3}); err != nil {
		return 0, err
	}
	e.entries[addr] = adiShimEntry{name: name, fn: fn}
	e.symbols[name] = addr
	return addr, nil
}

func (e *ADIEmu) addShimData(name string, data []byte) (uint64, error) {
	if addr, ok := e.symbols[name]; ok {
		return addr, nil
	}
	e.dataCursor = adiAlignUp(e.dataCursor, 8)
	sz := uint64(len(data))
	if sz < 8 {
		sz = 8
	}
	if e.dataCursor+sz > adiShimBase+adiShimTotal {
		return 0, errors.New("ADI shim data area exhausted")
	}
	addr := e.dataCursor
	e.dataCursor += sz
	if len(data) > 0 {
		if err := e.engine.MemWrite(addr, data); err != nil {
			return 0, err
		}
	}
	e.symbols[name] = addr
	return addr, nil
}

func (e *ADIEmu) resolveSymbol(name string) (uint64, error) {
	// Strip symbol version suffix like "@LIBC" if any.
	if idx := strings.IndexByte(name, '@'); idx >= 0 {
		name = name[:idx]
	}
	if addr, ok := e.symbols[name]; ok {
		return addr, nil
	}
	symName := name
	return e.addShim(symName, func() error {
		return fmt.Errorf("ADI guest called unimplemented import %q", symName)
	})
}

func (e *ADIEmu) dispatchShim(addr uint64, _ uint32) {
	entry, ok := e.entries[addr]
	if !ok {
		e.fail(fmt.Errorf("ADI guest entered unknown shim %#x", addr))
		return
	}
	if err := entry.fn(); err != nil {
		e.fail(fmt.Errorf("shim %s: %w", entry.name, err))
	}
}

func (e *ADIEmu) fail(err error) {
	if e.fault == nil {
		e.fault = err
	}
	_ = e.engine.Stop()
}

func (e *ADIEmu) arg(idx int) (uint64, error) {
	regs := [...]int{
		unicorn.RegRDI,
		unicorn.RegRSI,
		unicorn.RegRDX,
		unicorn.RegRCX,
		unicorn.RegR8,
		unicorn.RegR9,
	}
	if idx < len(regs) {
		return e.engine.RegRead(regs[idx])
	}
	rsp, err := e.engine.RegRead(unicorn.RegRSP)
	if err != nil {
		return 0, err
	}
	return e.readUint64(rsp + 8 + uint64(idx-len(regs))*8)
}

func (e *ADIEmu) ret(val uint64) error {
	return e.engine.RegWrite(unicorn.RegRAX, val)
}

func (e *ADIEmu) setErrno(code uint32) {
	_ = e.writeUint32(e.errnoAddr, code)
}

func (e *ADIEmu) mapOSErrno(err error) uint32 {
	if err == nil {
		return 0
	}
	if os.IsNotExist(err) {
		return linuxENOENT
	}
	if os.IsExist(err) {
		return linuxEEXIST
	}
	if os.IsPermission(err) {
		return linuxEACCES
	}
	var errno syscall.Errno
	if errors.As(err, &errno) {
		switch errno {
		case syscall.ENOENT:
			return linuxENOENT
		case syscall.EEXIST:
			return linuxEEXIST
		case syscall.EACCES, syscall.EPERM:
			return linuxEACCES
		case syscall.EBADF:
			return linuxEBADF
		case syscall.ENOTDIR:
			return linuxENOTDIR
		case syscall.EISDIR:
			return linuxEISDIR
		case syscall.EINVAL:
			return linuxEINVAL
		}
	}
	return linuxEIO
}

func (e *ADIEmu) readUint32(addr uint64) (uint32, error) {
	b, err := e.engine.MemRead(addr, 4)
	if err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint32(b), nil
}

func (e *ADIEmu) writeUint32(addr uint64, v uint32) error {
	var b [4]byte
	binary.LittleEndian.PutUint32(b[:], v)
	return e.engine.MemWrite(addr, b[:])
}

func (e *ADIEmu) readUint64(addr uint64) (uint64, error) {
	b, err := e.engine.MemRead(addr, 8)
	if err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint64(b), nil
}

func (e *ADIEmu) writeUint64(addr, v uint64) error {
	var b [8]byte
	binary.LittleEndian.PutUint64(b[:], v)
	return e.engine.MemWrite(addr, b[:])
}

func (e *ADIEmu) readCString(addr uint64) (string, error) {
	if addr == 0 {
		return "", nil
	}
	const maxLen = 4096
	buf := make([]byte, 0, 64)
	for len(buf) < maxLen {
		chunk, err := e.engine.MemRead(addr+uint64(len(buf)), 1)
		if err != nil {
			return "", err
		}
		if chunk[0] == 0 {
			return string(buf), nil
		}
		buf = append(buf, chunk[0])
	}
	return "", fmt.Errorf("guest C string at %#x exceeds %d bytes", addr, maxLen)
}

func (e *ADIEmu) heapAlloc(size uint64, zero bool) (uint64, error) {
	if size == 0 {
		size = 16
	}
	reserved := adiAlignUp(size, 16)
	var addr uint64
	for i, blk := range e.freeBlks {
		if blk.size >= reserved {
			addr = blk.addr
			if blk.size > reserved {
				e.freeBlks[i] = adiFreeBlk{addr: blk.addr + reserved, size: blk.size - reserved}
			} else {
				e.freeBlks = append(e.freeBlks[:i], e.freeBlks[i+1:]...)
			}
			break
		}
	}
	if addr == 0 {
		if e.heapCursor+reserved > adiHeapSize {
			return 0, fmt.Errorf("ADI guest heap exhausted (need %d)", reserved)
		}
		addr = adiHeapBase + e.heapCursor
		e.heapCursor += reserved
	}
	e.allocs[addr] = adiAlloc{size: size, reserved: reserved}
	if zero {
		if err := e.engine.MemWrite(addr, make([]byte, reserved)); err != nil {
			return 0, err
		}
	}
	return addr, nil
}

func (e *ADIEmu) heapFree(addr uint64) {
	if addr == 0 {
		return
	}
	a, ok := e.allocs[addr]
	if !ok {
		return
	}
	delete(e.allocs, addr)
	e.freeBlks = append(e.freeBlks, adiFreeBlk{addr: addr, size: a.reserved})
}

func (e *ADIEmu) writeLinuxStat(dst uint64, info os.FileInfo) error {
	var st [144]byte
	mode := uint32(info.Mode().Perm())
	switch {
	case info.Mode()&os.ModeSymlink != 0:
		mode |= 0120000
	case info.IsDir():
		mode |= 0040000
	default:
		mode |= 0100000
	}
	nlink := uint64(1)
	if info.IsDir() {
		nlink = 2
	}
	dev := uint64(1)
	ino := uint64(1)
	uid := uint32(0)
	gid := uint32(0)
	blksize := int64(4096)
	size := info.Size()
	blocks := (size + 511) / 512
	mtime := info.ModTime()

	if sys, ok := info.Sys().(*syscall.Stat_t); ok && sys != nil {
		dev = uint64(sys.Dev)
		ino = uint64(sys.Ino)
		nlink = uint64(sys.Nlink)
		uid = sys.Uid
		gid = sys.Gid
		if sys.Blksize > 0 {
			blksize = int64(sys.Blksize)
		}
		blocks = int64(sys.Blocks)
	}

	binary.LittleEndian.PutUint64(st[0x00:0x08], dev)
	binary.LittleEndian.PutUint64(st[0x08:0x10], ino)
	binary.LittleEndian.PutUint64(st[0x10:0x18], nlink)
	binary.LittleEndian.PutUint32(st[0x18:0x1c], mode)
	binary.LittleEndian.PutUint32(st[0x1c:0x20], uid)
	binary.LittleEndian.PutUint32(st[0x20:0x24], gid)
	binary.LittleEndian.PutUint32(st[0x24:0x28], 0)
	binary.LittleEndian.PutUint64(st[0x28:0x30], 0)
	binary.LittleEndian.PutUint64(st[0x30:0x38], uint64(size))
	binary.LittleEndian.PutUint64(st[0x38:0x40], uint64(blksize))
	binary.LittleEndian.PutUint64(st[0x40:0x48], uint64(blocks))
	binary.LittleEndian.PutUint64(st[0x48:0x50], uint64(mtime.Unix()))
	binary.LittleEndian.PutUint64(st[0x50:0x58], uint64(mtime.Nanosecond()))
	binary.LittleEndian.PutUint64(st[0x58:0x60], uint64(mtime.Unix()))
	binary.LittleEndian.PutUint64(st[0x60:0x68], uint64(mtime.Nanosecond()))
	binary.LittleEndian.PutUint64(st[0x68:0x70], uint64(mtime.Unix()))
	binary.LittleEndian.PutUint64(st[0x70:0x78], uint64(mtime.Nanosecond()))
	return e.engine.MemWrite(dst, st[:])
}

func (e *ADIEmu) registerShims() error {
	var err error
	e.errnoAddr, err = e.addShimData("__errno_slot", make([]byte, 8))
	if err != nil {
		return err
	}

	retZero := func() error { return e.ret(0) }
	for _, n := range []string{
		"pthread_once",
		"pthread_create",
		"pthread_mutex_lock",
		"pthread_mutex_unlock",
		"pthread_rwlock_init",
		"pthread_rwlock_destroy",
		"pthread_rwlock_rdlock",
		"pthread_rwlock_wrlock",
		"pthread_rwlock_unlock",
		"__cxa_atexit",
		"__cxa_finalize",
	} {
		if _, err := e.addShim(n, retZero); err != nil {
			return err
		}
	}

	mustAdd := func(name string, fn func() error) error {
		_, err := e.addShim(name, fn)
		return err
	}

	if err := mustAdd("__errno", func() error {
		return e.ret(e.errnoAddr)
	}); err != nil {
		return err
	}

	if err := mustAdd("__system_property_get", func() error {
		_, err := e.arg(0)
		if err != nil {
			return err
		}
		dst, err := e.arg(1)
		if err != nil {
			return err
		}
		const val = "no s/n number"
		if dst != 0 {
			b := append([]byte(val), 0)
			if err := e.engine.MemWrite(dst, b); err != nil {
				return err
			}
		}
		return e.ret(uint64(len(val)))
	}); err != nil {
		return err
	}

	if err := mustAdd("arc4random", func() error {
		var b [4]byte
		_, _ = rand.Read(b[:])
		return e.ret(uint64(binary.LittleEndian.Uint32(b[:])))
	}); err != nil {
		return err
	}

	if err := mustAdd("gettimeofday", func() error {
		tvAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		tzAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		now := time.Now()
		if tvAddr != 0 {
			var tv [16]byte
			binary.LittleEndian.PutUint64(tv[0:8], uint64(now.Unix()))
			binary.LittleEndian.PutUint64(tv[8:16], uint64(now.Nanosecond()/1000))
			if err := e.engine.MemWrite(tvAddr, tv[:]); err != nil {
				return err
			}
		}
		if tzAddr != 0 {
			if err := e.engine.MemWrite(tzAddr, make([]byte, 8)); err != nil {
				return err
			}
		}
		return e.ret(0)
	}); err != nil {
		return err
	}

	// Dynamic loader shims
	if err := mustAdd("dlopen", func() error {
		pathAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		p, err := e.readCString(pathAddr)
		if err != nil {
			return err
		}
		// Resolve missing relative path against libDir if needed.
		if _, stErr := os.Stat(p); stErr != nil {
			alt := filepath.Join(e.libDir, filepath.Base(p))
			if _, altErr := os.Stat(alt); altErr == nil {
				p = alt
			}
		}
		lib, err := e.loadELF(p)
		if err != nil {
			log.Printf("anisette: dlopen(%q) failed: %v", p, err)
			return e.ret(0)
		}
		h := e.nextHandle
		e.nextHandle++
		e.libs[h] = lib
		return e.ret(h)
	}); err != nil {
		return err
	}

	if err := mustAdd("dlsym", func() error {
		h, err := e.arg(0)
		if err != nil {
			return err
		}
		nameAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		symName, err := e.readCString(nameAddr)
		if err != nil {
			return err
		}
		lib, ok := e.libs[h]
		if !ok {
			return e.ret(0)
		}
		addr := lib.exports[symName]
		return e.ret(addr)
	}); err != nil {
		return err
	}

	if err := mustAdd("dlclose", func() error {
		h, err := e.arg(0)
		if err != nil {
			return err
		}
		delete(e.libs, h)
		return e.ret(0)
	}); err != nil {
		return err
	}

	// Memory shims
	if err := mustAdd("malloc", func() error {
		sz, err := e.arg(0)
		if err != nil {
			return err
		}
		ptr, err := e.heapAlloc(sz, false)
		if err != nil {
			return err
		}
		return e.ret(ptr)
	}); err != nil {
		return err
	}

	if err := mustAdd("calloc", func() error {
		nmemb, err := e.arg(0)
		if err != nil {
			return err
		}
		sz, err := e.arg(1)
		if err != nil {
			return err
		}
		ptr, err := e.heapAlloc(nmemb*sz, true)
		if err != nil {
			return err
		}
		return e.ret(ptr)
	}); err != nil {
		return err
	}

	if err := mustAdd("realloc", func() error {
		oldPtr, err := e.arg(0)
		if err != nil {
			return err
		}
		newSz, err := e.arg(1)
		if err != nil {
			return err
		}
		if oldPtr == 0 {
			ptr, err := e.heapAlloc(newSz, false)
			if err != nil {
				return err
			}
			return e.ret(ptr)
		}
		if newSz == 0 {
			e.heapFree(oldPtr)
			return e.ret(0)
		}
		newPtr, err := e.heapAlloc(newSz, false)
		if err != nil {
			return err
		}
		if a, ok := e.allocs[oldPtr]; ok {
			copySz := a.size
			if newSz < copySz {
				copySz = newSz
			}
			if copySz > 0 {
				data, err := e.engine.MemRead(oldPtr, copySz)
				if err != nil {
					return err
				}
				if err := e.engine.MemWrite(newPtr, data); err != nil {
					return err
				}
			}
			e.heapFree(oldPtr)
		}
		return e.ret(newPtr)
	}); err != nil {
		return err
	}

	if err := mustAdd("free", func() error {
		ptr, err := e.arg(0)
		if err != nil {
			return err
		}
		e.heapFree(ptr)
		return e.ret(0)
	}); err != nil {
		return err
	}

	memcpyFn := func() error {
		dst, err := e.arg(0)
		if err != nil {
			return err
		}
		src, err := e.arg(1)
		if err != nil {
			return err
		}
		n, err := e.arg(2)
		if err != nil {
			return err
		}
		if n > 0 {
			data, err := e.engine.MemRead(src, n)
			if err != nil {
				return err
			}
			if err := e.engine.MemWrite(dst, data); err != nil {
				return err
			}
		}
		return e.ret(dst)
	}
	for _, n := range []string{"memcpy", "__memcpy_chk", "memmove", "__memmove_chk"} {
		if err := mustAdd(n, memcpyFn); err != nil {
			return err
		}
	}

	if err := mustAdd("memset", func() error {
		dst, err := e.arg(0)
		if err != nil {
			return err
		}
		val, err := e.arg(1)
		if err != nil {
			return err
		}
		n, err := e.arg(2)
		if err != nil {
			return err
		}
		if n > 0 {
			buf := bytes.Repeat([]byte{byte(val)}, int(n))
			if err := e.engine.MemWrite(dst, buf); err != nil {
				return err
			}
		}
		return e.ret(dst)
	}); err != nil {
		return err
	}

	if err := mustAdd("memcmp", func() error {
		a, err := e.arg(0)
		if err != nil {
			return err
		}
		b, err := e.arg(1)
		if err != nil {
			return err
		}
		n, err := e.arg(2)
		if err != nil {
			return err
		}
		if n == 0 {
			return e.ret(0)
		}
		ba, err := e.engine.MemRead(a, n)
		if err != nil {
			return err
		}
		bb, err := e.engine.MemRead(b, n)
		if err != nil {
			return err
		}
		return e.ret(uint64(int64(bytes.Compare(ba, bb))))
	}); err != nil {
		return err
	}

	if err := mustAdd("strncpy", func() error {
		dst, err := e.arg(0)
		if err != nil {
			return err
		}
		src, err := e.arg(1)
		if err != nil {
			return err
		}
		n, err := e.arg(2)
		if err != nil {
			return err
		}
		if n > 0 {
			out := make([]byte, n)
			s, err := e.readCString(src)
			if err != nil {
				return err
			}
			copy(out, s)
			if err := e.engine.MemWrite(dst, out); err != nil {
				return err
			}
		}
		return e.ret(dst)
	}); err != nil {
		return err
	}

	if err := mustAdd("strlen", func() error {
		sAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		s, err := e.readCString(sAddr)
		if err != nil {
			return err
		}
		return e.ret(uint64(len(s)))
	}); err != nil {
		return err
	}

	if err := mustAdd("strcmp", func() error {
		aAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		bAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		a, err := e.readCString(aAddr)
		if err != nil {
			return err
		}
		b, err := e.readCString(bAddr)
		if err != nil {
			return err
		}
		return e.ret(uint64(int64(strings.Compare(a, b))))
	}); err != nil {
		return err
	}

	if err := mustAdd("strncmp", func() error {
		aAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		bAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		n, err := e.arg(2)
		if err != nil {
			return err
		}
		if n == 0 {
			return e.ret(0)
		}
		a, err := e.readCString(aAddr)
		if err != nil {
			return err
		}
		b, err := e.readCString(bAddr)
		if err != nil {
			return err
		}
		if uint64(len(a)) > n {
			a = a[:n]
		}
		if uint64(len(b)) > n {
			b = b[:n]
		}
		return e.ret(uint64(int64(strings.Compare(a, b))))
	}); err != nil {
		return err
	}

	// File I/O shims (Linux x86_64 flags/stat translated cleanly across Linux & iOS Darwin)
	if err := mustAdd("open", func() error {
		pathAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		lflags, err := e.arg(1)
		if err != nil {
			return err
		}
		lmode, err := e.arg(2)
		if err != nil {
			return err
		}
		p, err := e.readCString(pathAddr)
		if err != nil {
			return err
		}

		var goFlags int
		switch lflags & linuxOAccMode {
		case linuxOWrOnly:
			goFlags = os.O_WRONLY
		case linuxORdWr:
			goFlags = os.O_RDWR
		default:
			goFlags = os.O_RDONLY
		}
		if lflags&linuxOCreat != 0 {
			goFlags |= os.O_CREATE
		}
		if lflags&linuxOExcl != 0 {
			goFlags |= os.O_EXCL
		}
		if lflags&linuxOTrunc != 0 {
			goFlags |= os.O_TRUNC
		}
		if lflags&linuxOAppend != 0 {
			goFlags |= os.O_APPEND
		}
		perm := os.FileMode(lmode & 0777)
		if perm == 0 {
			perm = 0644
		}

		f, err := os.OpenFile(p, goFlags, perm)
		if err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		fd := e.nextFD
		e.nextFD++
		e.fds[fd] = f
		e.setErrno(0)
		return e.ret(uint64(fd))
	}); err != nil {
		return err
	}

	if err := mustAdd("close", func() error {
		fdVal, err := e.arg(0)
		if err != nil {
			return err
		}
		fd := int(int32(fdVal))
		f, ok := e.fds[fd]
		if !ok {
			e.setErrno(linuxEBADF)
			return e.ret(math.MaxUint64)
		}
		delete(e.fds, fd)
		if err := f.Close(); err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		e.setErrno(0)
		return e.ret(0)
	}); err != nil {
		return err
	}

	if err := mustAdd("read", func() error {
		fdVal, err := e.arg(0)
		if err != nil {
			return err
		}
		bufAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		count, err := e.arg(2)
		if err != nil {
			return err
		}
		f, ok := e.fds[int(int32(fdVal))]
		if !ok {
			e.setErrno(linuxEBADF)
			return e.ret(math.MaxUint64)
		}
		if count == 0 {
			return e.ret(0)
		}
		if count > 16<<20 {
			count = 16 << 20
		}
		buf := make([]byte, count)
		n, err := f.Read(buf)
		if err != nil && !errors.Is(err, io.EOF) {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		if n > 0 {
			if err := e.engine.MemWrite(bufAddr, buf[:n]); err != nil {
				return err
			}
		}
		e.setErrno(0)
		return e.ret(uint64(n))
	}); err != nil {
		return err
	}

	if err := mustAdd("write", func() error {
		fdVal, err := e.arg(0)
		if err != nil {
			return err
		}
		bufAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		count, err := e.arg(2)
		if err != nil {
			return err
		}
		f, ok := e.fds[int(int32(fdVal))]
		if !ok {
			e.setErrno(linuxEBADF)
			return e.ret(math.MaxUint64)
		}
		if count == 0 {
			return e.ret(0)
		}
		data, err := e.engine.MemRead(bufAddr, count)
		if err != nil {
			return err
		}
		n, err := f.Write(data)
		if err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		e.setErrno(0)
		return e.ret(uint64(n))
	}); err != nil {
		return err
	}

	if err := mustAdd("lstat", func() error {
		pathAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		stAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		p, err := e.readCString(pathAddr)
		if err != nil {
			return err
		}
		info, err := os.Lstat(p)
		if err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		if err := e.writeLinuxStat(stAddr, info); err != nil {
			return err
		}
		e.setErrno(0)
		return e.ret(0)
	}); err != nil {
		return err
	}

	if err := mustAdd("fstat", func() error {
		fdVal, err := e.arg(0)
		if err != nil {
			return err
		}
		stAddr, err := e.arg(1)
		if err != nil {
			return err
		}
		f, ok := e.fds[int(int32(fdVal))]
		if !ok {
			e.setErrno(linuxEBADF)
			return e.ret(math.MaxUint64)
		}
		info, err := f.Stat()
		if err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		if err := e.writeLinuxStat(stAddr, info); err != nil {
			return err
		}
		e.setErrno(0)
		return e.ret(0)
	}); err != nil {
		return err
	}

	if err := mustAdd("ftruncate", func() error {
		fdVal, err := e.arg(0)
		if err != nil {
			return err
		}
		length, err := e.arg(1)
		if err != nil {
			return err
		}
		f, ok := e.fds[int(int32(fdVal))]
		if !ok {
			e.setErrno(linuxEBADF)
			return e.ret(math.MaxUint64)
		}
		if err := f.Truncate(int64(length)); err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		e.setErrno(0)
		return e.ret(0)
	}); err != nil {
		return err
	}

	if err := mustAdd("mkdir", func() error {
		pathAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		mode, err := e.arg(1)
		if err != nil {
			return err
		}
		p, err := e.readCString(pathAddr)
		if err != nil {
			return err
		}
		perm := os.FileMode(mode & 0777)
		if perm == 0 {
			perm = 0755
		}
		if err := os.Mkdir(p, perm); err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		e.setErrno(0)
		return e.ret(0)
	}); err != nil {
		return err
	}

	if err := mustAdd("chmod", func() error {
		pathAddr, err := e.arg(0)
		if err != nil {
			return err
		}
		mode, err := e.arg(1)
		if err != nil {
			return err
		}
		p, err := e.readCString(pathAddr)
		if err != nil {
			return err
		}
		if err := os.Chmod(p, os.FileMode(mode&0777)); err != nil {
			e.setErrno(e.mapOSErrno(err))
			return e.ret(math.MaxUint64)
		}
		e.setErrno(0)
		return e.ret(0)
	}); err != nil {
		return err
	}

	if err := mustAdd("umask", func() error {
		return e.ret(0022)
	}); err != nil {
		return err
	}

	return nil
}

func (e *ADIEmu) beginCall() {
	e.scratchCursor = 0
}

func (e *ADIEmu) scratch(data []byte, size uint64) (uint64, error) {
	if size == 0 {
		size = 1
	}
	reserved := adiAlignUp(size, 16)
	if e.scratchCursor+reserved > adiScratchSz {
		return 0, errors.New("ADI scratch space exhausted")
	}
	addr := adiScratchB + e.scratchCursor
	e.scratchCursor += reserved
	if len(data) > 0 {
		if err := e.engine.MemWrite(addr, data); err != nil {
			return 0, err
		}
	} else {
		if err := e.engine.MemWrite(addr, make([]byte, size)); err != nil {
			return 0, err
		}
	}
	return addr, nil
}

func (e *ADIEmu) scratchCString(s string) (uint64, error) {
	b := append([]byte(s), 0)
	return e.scratch(b, uint64(len(b)))
}

func (e *ADIEmu) invoke(fn uint64, args ...uint64) (int32, error) {
	if e.closed {
		return 0, errors.New("ADI emulator closed")
	}
	regs := [...]int{
		unicorn.RegRDI,
		unicorn.RegRSI,
		unicorn.RegRDX,
		unicorn.RegRCX,
		unicorn.RegR8,
		unicorn.RegR9,
	}
	for i, r := range regs {
		var v uint64
		if i < len(args) {
			v = args[i]
		}
		if err := e.engine.RegWrite(r, v); err != nil {
			return 0, err
		}
	}
	extra := 0
	if len(args) > len(regs) {
		extra = len(args) - len(regs)
	}
	sp := adiStackEnd - uint64(extra+1)*8
	if sp%16 != 8 {
		sp -= 8
	}
	if err := e.writeUint64(sp, adiReturnAddr); err != nil {
		return 0, err
	}
	for i := 0; i < extra; i++ {
		if err := e.writeUint64(sp+8+uint64(i)*8, args[len(regs)+i]); err != nil {
			return 0, err
		}
	}
	if err := e.engine.RegWrite(unicorn.RegRSP, sp); err != nil {
		return 0, err
	}
	e.fault = nil
	if err := e.engine.StartBounded(fn, adiReturnAddr, adiGuestTimeout, 0); err != nil {
		if e.fault != nil {
			return 0, e.fault
		}
		rip, _ := e.engine.RegRead(unicorn.RegRIP)
		return 0, fmt.Errorf("ADI emu failed at rip=%#x: %w", rip, err)
	}
	if e.fault != nil {
		return 0, e.fault
	}
	rip, err := e.engine.RegRead(unicorn.RegRIP)
	if err != nil {
		return 0, err
	}
	if rip != adiReturnAddr {
		return 0, fmt.Errorf("ADI guest stopped unexpectedly at %#x", rip)
	}
	rax, err := e.engine.RegRead(unicorn.RegRAX)
	if err != nil {
		return 0, err
	}
	return int32(rax), nil
}

func (e *ADIEmu) disposeGuestPtr(ptr uint64) {
	if ptr == 0 {
		return
	}
	_, _ = e.invoke(e.entry.dispose, ptr)
}

func (e *ADIEmu) LoadLibraryWithPath(path string) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()
	pAddr, err := e.scratchCString(path)
	if err != nil {
		return err
	}
	rc, err := e.invoke(e.entry.loadLibraryWithPath, pAddr)
	if err != nil {
		return err
	}
	if rc != 0 {
		return fmt.Errorf("ADILoadLibraryWithPath returned %d", rc)
	}
	return nil
}

func (e *ADIEmu) SetProvisioningPath(path string) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()
	pAddr, err := e.scratchCString(path)
	if err != nil {
		return err
	}
	rc, err := e.invoke(e.entry.setProvisioningPath, pAddr)
	if err != nil {
		return err
	}
	if rc != 0 {
		return fmt.Errorf("ADISetProvisioningPath returned %d", rc)
	}
	return nil
}

func (e *ADIEmu) SetAndroidID(id string) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()
	b := []byte(id)
	idAddr, err := e.scratch(b, uint64(len(b)))
	if err != nil {
		return err
	}
	rc, err := e.invoke(e.entry.setAndroidID, idAddr, uint64(len(b)))
	if err != nil {
		return err
	}
	if rc != 0 {
		return fmt.Errorf("ADISetAndroidID returned %d", rc)
	}
	return nil
}

func (e *ADIEmu) IsMachineProvisioned(dsId uint64) (bool, error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()
	rc, err := e.invoke(e.entry.getLoginCode, dsId)
	if err != nil {
		return false, err
	}
	if rc == 0 {
		return true, nil
	}
	if rc == -45061 {
		return false, nil
	}
	return false, fmt.Errorf("ADIGetLoginCode returned %d", rc)
}

func (e *ADIEmu) StartProvisioning(dsId uint64, spim []byte) (cpim []byte, session uint32, err error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()

	spimAddr, err := e.scratch(spim, uint64(len(spim)))
	if err != nil {
		return nil, 0, err
	}
	cpimPtrField, err := e.scratch(nil, 8)
	if err != nil {
		return nil, 0, err
	}
	cpimLenField, err := e.scratch(nil, 4)
	if err != nil {
		return nil, 0, err
	}
	sessionField, err := e.scratch(nil, 4)
	if err != nil {
		return nil, 0, err
	}

	rc, err := e.invoke(
		e.entry.provisioningStart,
		dsId,
		spimAddr,
		uint64(len(spim)),
		cpimPtrField,
		cpimLenField,
		sessionField,
	)
	if err != nil {
		return nil, 0, err
	}
	if rc != 0 {
		return nil, 0, fmt.Errorf("ADIProvisioningStart returned %d", rc)
	}

	cpimPtr, err := e.readUint64(cpimPtrField)
	if err != nil {
		return nil, 0, err
	}
	cpimLen, err := e.readUint32(cpimLenField)
	if err != nil {
		return nil, 0, err
	}
	session, err = e.readUint32(sessionField)
	if err != nil {
		return nil, 0, err
	}
	if cpimPtr != 0 && cpimLen > 0 {
		cpim, err = e.engine.MemRead(cpimPtr, uint64(cpimLen))
		e.disposeGuestPtr(cpimPtr)
		if err != nil {
			return nil, 0, err
		}
	}
	return cpim, session, nil
}

func (e *ADIEmu) EndProvisioning(session uint32, ptm, tk []byte) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()

	ptmAddr, err := e.scratch(ptm, uint64(len(ptm)))
	if err != nil {
		return err
	}
	tkAddr, err := e.scratch(tk, uint64(len(tk)))
	if err != nil {
		return err
	}
	rc, err := e.invoke(
		e.entry.provisioningEnd,
		uint64(session),
		ptmAddr,
		uint64(len(ptm)),
		tkAddr,
		uint64(len(tk)),
	)
	if err != nil {
		return err
	}
	if rc != 0 {
		return fmt.Errorf("ADIProvisioningEnd returned %d", rc)
	}
	return nil
}

func (e *ADIEmu) DestroyProvisioning(session uint32) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()
	_, _ = e.invoke(e.entry.provisioningDestroy, uint64(session))
}

func (e *ADIEmu) EraseProvisioning(dsId uint64) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()
	rc, err := e.invoke(e.entry.provisioningErase, dsId)
	if err != nil {
		return err
	}
	if rc != 0 && rc != -45062 {
		return fmt.Errorf("ADIProvisioningErase returned %d", rc)
	}
	return nil
}

func (e *ADIEmu) RequestOTP(dsId uint64) (mid []byte, otp []byte, err error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.beginCall()

	midPtrField, err := e.scratch(nil, 8)
	if err != nil {
		return nil, nil, err
	}
	midLenField, err := e.scratch(nil, 4)
	if err != nil {
		return nil, nil, err
	}
	otpPtrField, err := e.scratch(nil, 8)
	if err != nil {
		return nil, nil, err
	}
	otpLenField, err := e.scratch(nil, 4)
	if err != nil {
		return nil, nil, err
	}

	rc, err := e.invoke(
		e.entry.otpRequest,
		dsId,
		midPtrField,
		midLenField,
		otpPtrField,
		otpLenField,
	)
	if err != nil {
		return nil, nil, err
	}
	if rc != 0 {
		return nil, nil, fmt.Errorf("ADIOTPRequest returned %d", rc)
	}

	midPtr, err := e.readUint64(midPtrField)
	if err != nil {
		return nil, nil, err
	}
	midLen, err := e.readUint32(midLenField)
	if err != nil {
		return nil, nil, err
	}
	otpPtr, err := e.readUint64(otpPtrField)
	if err != nil {
		return nil, nil, err
	}
	otpLen, err := e.readUint32(otpLenField)
	if err != nil {
		return nil, nil, err
	}

	if midPtr != 0 && midLen > 0 {
		mid, err = e.engine.MemRead(midPtr, uint64(midLen))
		e.disposeGuestPtr(midPtr)
		if err != nil {
			if otpPtr != 0 {
				e.disposeGuestPtr(otpPtr)
			}
			return nil, nil, err
		}
	}
	if otpPtr != 0 && otpLen > 0 {
		otp, err = e.engine.MemRead(otpPtr, uint64(otpLen))
		e.disposeGuestPtr(otpPtr)
		if err != nil {
			return nil, nil, err
		}
	}
	return mid, otp, nil
}
