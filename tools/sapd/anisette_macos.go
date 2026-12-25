// Pure-Go Unicorn x86-64 Mach-O emulator for Apple's macOS 26.7.1 CoreADI (adid) binary.
// Emulates adid in-memory with a virtual filesystem and synthetic XPC peer, producing genuine
// macOS-platform Anisette MID/OTP/RINFO accepted by Apple GrandSlam (gsa.apple.com) post-Oct 2026.
package main

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"math"
	"os"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/majd/ipatool/v2/internal/sap/unicorn"
)

const (
	macosCoreADISHA256 = "4b6b320f08edcf5d65ed1141399b76a8d9323fee2045c577c5d2f30f35a5dae1"
	macosCoreADIEntry  = uint64(0x100030eb0)
	macosClientInfo    = "<MacBookPro16,2> <macOS;26.7.1;25G241> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
	macosUserAgent     = "akd/1.0 CFNetwork/3860.100.1 Darwin/25.0.0"

	ucX86RegRBP = 36

	macReturnAddr = uint64(0x40000000)
	macHeapBase   = uint64(0x40010000)
	macHeapSize   = uint64(0x01000000)
	macStackBase  = uint64(0x50000000)
	macStackSize  = uint64(0x00200000)
	macStubBase   = uint64(0x60000000)
	macStubSize   = uint64(0x20000)
	macDataBase   = uint64(0x60020000)
	macScratchB   = uint64(0x60040000)
	macObjectB    = uint64(0x60080000)
	macArenaSize  = uint64(0x40000)

	opIsProvisioned      = uint32(0xb0eda7af)
	opStartProvisioning  = uint32(0x716bd86c)
	opFinishProvisioning = uint32(0x0b2b3196)
	opCancelProvisioning = uint32(0x55a637c0)
	opRequestOTP         = uint32(0xcfe0b46a)
	opSetRouting         = uint32(0x632b8d6e)
	opGetRouting         = uint32(0x85fe63b0)
)

var macDataSymbols = map[string]bool{
	"stack_chk_guard":                true,
	"kCFAllocatorDefault":            true,
	"kCFBooleanFalse":                true,
	"kCFBooleanTrue":                 true,
	"kCFErrorDomainOSStatus":         true,
	"kCFURLFileSecurityKey":          true,
	"kCFURLIsDirectoryKey":           true,
	"kCFURLIsHiddenKey":              true,
	"kCFURLTypeIdentifierKey":        true,
	"kUTTypePlainText":               true,
	"kCFAllocatorNull":               true,
	"kCFRunLoopCommonModes":          true,
	"NSConcreteGlobalBlock":          true,
	"NSConcreteStackBlock":           true,
	"CFConstantStringClassReference": true,
	"dispatch_main_q":                true,
	"os_log_default":                 true,
	"mach_task_self_":                true,
	"xpc_type_dictionary":            true,
	"xpc_type_error":                 true,
	"xpc_error_connection_invalid":   true,
}

// --- Mach-O 64 thin x86_64 parser ---

type machoSegment struct {
	name       string
	addr       uint64
	size       uint64
	fileOffset uint64
	fileSize   uint64
	prot       uint32
}

type machoBind struct {
	addr   uint64
	symbol string
	addend int64
}

type machoImage struct {
	raw      []byte
	segments []machoSegment
	bindings []machoBind
}

func readLEB(d []byte, pos *int, signed bool) (uint64, error) {
	var val uint64
	for i := 0; i < 10; i++ {
		if *pos >= len(d) {
			return 0, errors.New("truncated LEB")
		}
		b := d[*pos]
		*pos++
		val |= uint64(b&0x7f) << (i * 7)
		if b&0x80 == 0 {
			if signed && i < 9 && b&0x40 != 0 {
				val |= ^uint64(0) << ((i + 1) * 7)
			}
			return val, nil
		}
	}
	return 0, errors.New("LEB overflow")
}

func parseMachOImage(data []byte) (*machoImage, error) {
	if len(data) < 32 {
		return nil, errors.New("Mach-O too small")
	}
	if binary.LittleEndian.Uint32(data[0:4]) != 0xfeedfacf ||
		binary.LittleEndian.Uint32(data[4:8]) != 0x01000007 ||
		binary.LittleEndian.Uint32(data[12:16]) != 2 {
		return nil, errors.New("expected thin x86_64 Mach-O executable")
	}
	ncmds := int(binary.LittleEndian.Uint32(data[16:20]))
	sizeofcmds := int(binary.LittleEndian.Uint32(data[20:24]))
	if 32+sizeofcmds > len(data) {
		return nil, errors.New("Mach-O load commands truncated")
	}
	cmds := data[32 : 32+sizeofcmds]
	img := &machoImage{raw: data}

	type bindStream struct {
		off  int
		size int
		lazy bool
	}
	var streams []bindStream
	off := 0
	for i := 0; i < ncmds; i++ {
		if off+8 > len(cmds) {
			return nil, errors.New("load command truncated")
		}
		cmd := binary.LittleEndian.Uint32(cmds[off : off+4])
		cmdsize := int(binary.LittleEndian.Uint32(cmds[off+4 : off+8]))
		if cmdsize < 8 || off+cmdsize > len(cmds) {
			return nil, errors.New("invalid load command size")
		}
		c := cmds[off : off+cmdsize]
		off += cmdsize
		switch cmd {
		case 0x19: // LC_SEGMENT_64
			nameRaw := c[8:24]
			if z := bytes.IndexByte(nameRaw, 0); z >= 0 {
				nameRaw = nameRaw[:z]
			}
			img.segments = append(img.segments, machoSegment{
				name:       string(nameRaw),
				addr:       binary.LittleEndian.Uint64(c[24:32]),
				size:       binary.LittleEndian.Uint64(c[32:40]),
				fileOffset: binary.LittleEndian.Uint64(c[40:48]),
				fileSize:   binary.LittleEndian.Uint64(c[48:56]),
				prot:       binary.LittleEndian.Uint32(c[60:64]),
			})
		case 0x22, 0x80000022: // LC_DYLD_INFO / LC_DYLD_INFO_ONLY
			streams = append(streams,
				bindStream{int(binary.LittleEndian.Uint32(c[16:20])), int(binary.LittleEndian.Uint32(c[20:24])), false},
				bindStream{int(binary.LittleEndian.Uint32(c[24:28])), int(binary.LittleEndian.Uint32(c[28:32])), false},
				bindStream{int(binary.LittleEndian.Uint32(c[32:36])), int(binary.LittleEndian.Uint32(c[36:40])), true},
			)
		}
	}

	for _, st := range streams {
		if st.size == 0 {
			continue
		}
		if st.off+st.size > len(data) {
			return nil, errors.New("dyld bind stream out of range")
		}
		if err := img.decodeBind(data[st.off:st.off+st.size], st.lazy); err != nil {
			return nil, err
		}
	}
	return img, nil
}

func (img *machoImage) decodeBind(d []byte, lazy bool) error {
	pos := 0
	segIdx := 0
	var segOff uint64
	var addend int64
	var sym string

	for pos < len(d) {
		b := d[pos]
		pos++
		imm := b & 0x0f
		switch b & 0xf0 {
		case 0x00: // DONE
			if !lazy {
				return nil
			}
		case 0x10, 0x30:
			// SET_DYLIB_ORDINAL_IMM / SET_DYLIB_SPECIAL_IMM
		case 0x20: // SET_DYLIB_ORDINAL_ULEB
			if _, err := readLEB(d, &pos, false); err != nil {
				return err
			}
		case 0x40: // SET_SYMBOL_TRAILING_FLAGS_IMM
			z := bytes.IndexByte(d[pos:], 0)
			if z < 0 {
				return errors.New("unterminated bind symbol")
			}
			sym = string(d[pos : pos+z])
			pos += z + 1
		case 0x50: // SET_TYPE_IMM
			if imm != 1 {
				return fmt.Errorf("unsupported bind type %d", imm)
			}
		case 0x60: // SET_ADDEND_SLEB
			v, err := readLEB(d, &pos, true)
			if err != nil {
				return err
			}
			addend = int64(v)
		case 0x70: // SET_SEGMENT_AND_OFFSET_ULEB
			segIdx = int(imm)
			v, err := readLEB(d, &pos, false)
			if err != nil {
				return err
			}
			segOff = v
		case 0x80: // ADD_ADDR_ULEB
			v, err := readLEB(d, &pos, false)
			if err != nil {
				return err
			}
			segOff += v
		case 0x90, 0xa0, 0xb0, 0xc0:
			var count, skip uint64 = 1, 0
			var err error
			switch b & 0xf0 {
			case 0xa0:
				skip, err = readLEB(d, &pos, false)
			case 0xb0:
				skip = uint64(imm) * 8
			case 0xc0:
				count, err = readLEB(d, &pos, false)
				if err == nil {
					skip, err = readLEB(d, &pos, false)
				}
			}
			if err != nil {
				return err
			}
			for i := uint64(0); i < count; i++ {
				if segIdx < 0 || segIdx >= len(img.segments) {
					return errors.New("bad bind segment")
				}
				s := img.segments[segIdx]
				img.bindings = append(img.bindings, machoBind{
					addr:   s.addr + segOff,
					symbol: sym,
					addend: addend,
				})
				segOff += 8 + skip
			}
		default:
			return fmt.Errorf("unsupported dyld bind opcode %#x", b)
		}
	}
	return nil
}

// --- In-memory macOS virtual filesystem (matches adi-macos/src/filesystem.rs) ---

type macVFD struct {
	path   string
	offset int
	flags  uint64
}

type macVFS struct {
	files  map[string][]byte
	dirs   map[string]bool
	fds    map[uint64]*macVFD
	nextFD uint64
}

func newMacVFS() *macVFS {
	return &macVFS{
		files: map[string][]byte{
			"/var/db/.AppleSetupUser": {},
		},
		dirs: map[string]bool{
			"/":                true,
			"/Users":           true,
			"/Users/Shared":    true,
			"/var":             true,
			"/var/db":          true,
			"/var/db/fpsd":     true,
			"/var/db/fpsd/adi": true,
		},
		fds:    make(map[uint64]*macVFD),
		nextFD: 3,
	}
}

func validMacPath(p string) bool {
	if !strings.HasPrefix(p, "/") || len(p) > 4096 || strings.ContainsRune(p, 0) {
		return false
	}
	if p == "/" {
		return true
	}
	for _, seg := range strings.Split(p[1:], "/") {
		if seg == "" || seg == "." || seg == ".." {
			return false
		}
	}
	return true
}

func parentDir(p string) string {
	idx := strings.LastIndexByte(p, '/')
	if idx <= 0 {
		return "/"
	}
	return p[:idx]
}

func (fs *macVFS) exists(p string) bool {
	_, f := fs.files[p]
	return f || fs.dirs[p]
}

func (fs *macVFS) open(p string, flags uint64) (uint64, int32) {
	if !validMacPath(p) {
		return 0, 22
	}
	if fs.dirs[p] {
		return 0, 21
	}
	if _, ok := fs.files[p]; !ok {
		if flags&0x200 == 0 { // Darwin O_CREAT = 0x200
			return 0, 2
		}
		if !fs.dirs[parentDir(p)] {
			return 0, 2
		}
		fs.files[p] = []byte{}
	}
	if flags&0x400 != 0 { // Darwin O_TRUNC = 0x400
		if flags&3 == 0 {
			return 0, 9
		}
		fs.files[p] = []byte{}
	}
	fd := fs.nextFD
	fs.nextFD++
	fs.fds[fd] = &macVFD{path: p, offset: 0, flags: flags}
	return fd, 0
}

func (fs *macVFS) close(fd uint64) int32 {
	if _, ok := fs.fds[fd]; !ok {
		return 9
	}
	delete(fs.fds, fd)
	return 0
}

func (fs *macVFS) read(fd uint64, n int) ([]byte, int32) {
	d, ok := fs.fds[fd]
	if !ok || d.flags&3 == 1 {
		return nil, 9
	}
	data, ok := fs.files[d.path]
	if !ok {
		return nil, 2
	}
	start := d.offset
	if start > len(data) {
		start = len(data)
	}
	end := start + n
	if end > len(data) {
		end = len(data)
	}
	d.offset = end
	out := make([]byte, end-start)
	copy(out, data[start:end])
	return out, 0
}

func (fs *macVFS) write(fd uint64, b []byte) (int, int32) {
	d, ok := fs.fds[fd]
	if !ok || d.flags&3 == 0 {
		return 0, 9
	}
	cur, ok := fs.files[d.path]
	if !ok {
		return 0, 2
	}
	end := d.offset + len(b)
	if end > 1024*1024 {
		return 0, 28
	}
	if end > len(cur) {
		grown := make([]byte, end)
		copy(grown, cur)
		cur = grown
	}
	copy(cur[d.offset:end], b)
	fs.files[d.path] = cur
	d.offset = end
	return len(b), 0
}

func (fs *macVFS) truncate(fd uint64, sz int) int32 {
	d, ok := fs.fds[fd]
	if !ok || d.flags&3 == 0 {
		return 9
	}
	cur, ok := fs.files[d.path]
	if !ok {
		return 2
	}
	if sz < 0 || sz > 1024*1024 {
		return 28
	}
	out := make([]byte, sz)
	copy(out, cur)
	fs.files[d.path] = out
	return 0
}

func (fs *macVFS) mkdir(p string) int32 {
	if !validMacPath(p) {
		return 22
	}
	if fs.exists(p) {
		return 17
	}
	if !fs.dirs[parentDir(p)] {
		return 2
	}
	fs.dirs[p] = true
	return 0
}

func (fs *macVFS) unlink(p string) int32 {
	for _, d := range fs.fds {
		if d.path == p {
			return 16
		}
	}
	if _, ok := fs.files[p]; !ok {
		return 2
	}
	delete(fs.files, p)
	return 0
}

func (fs *macVFS) stat(p string) ([144]byte, int32) {
	var raw [144]byte
	if !validMacPath(p) {
		return raw, 22
	}
	isDir := fs.dirs[p]
	var size uint64
	if !isDir {
		data, ok := fs.files[p]
		if !ok {
			return raw, 2
		}
		size = uint64(len(data))
	}
	crc := ^uint32(0)
	for i := 0; i < len(p); i++ {
		crc ^= uint32(p[i])
		for bit := 0; bit < 8; bit++ {
			if crc&1 != 0 {
				crc = (crc >> 1) ^ 0xedb88320
			} else {
				crc >>= 1
			}
		}
	}
	binary.LittleEndian.PutUint32(raw[0:4], 0x1000003)
	mode := uint16(0100000 | 0755)
	nlink := uint16(1)
	if isDir {
		mode = uint16(0040000 | 0755)
		nlink = 2
	}
	binary.LittleEndian.PutUint16(raw[4:6], mode)
	binary.LittleEndian.PutUint16(raw[6:8], nlink)
	binary.LittleEndian.PutUint64(raw[8:16], 0x10000+uint64(^crc&0xfffff))
	binary.LittleEndian.PutUint32(raw[16:20], 501)
	binary.LittleEndian.PutUint32(raw[20:24], 20)
	binary.LittleEndian.PutUint64(raw[96:104], size)
	binary.LittleEndian.PutUint64(raw[104:112], (size+511)/512)
	binary.LittleEndian.PutUint32(raw[112:116], 4096)
	return raw, 0
}

func (fs *macVFS) statFD(fd uint64) ([144]byte, int32) {
	d, ok := fs.fds[fd]
	if !ok {
		return [144]byte{}, 9
	}
	return fs.stat(d.path)
}

// --- Synthetic XPC / CF object model ---

type macObjKind int

const (
	objData macObjKind = iota
	objListener
	objPeer
	objDict
	objString
	objURL
)

type macObj struct {
	kind macObjKind
	data []byte
	dict map[string][]byte
	str  string
}

type macHeapAlloc struct {
	size     uint64
	reserved uint64
}

type macFreeBlk struct {
	addr uint64
	size uint64
}

type macADIStateFile struct {
	Provider     string            `json:"provider"`
	Version      int               `json:"version"`
	BinarySHA256 string            `json:"binary_sha256"`
	Identifier   string            `json:"identifier"` // 16-byte hex
	HostUUID     string            `json:"host_uuid"`  // 16-byte hex
	RoutingInfo  uint64            `json:"routing_info"`
	Files        map[string]string `json:"files"`
}

// MacOSADIEmu runs macOS 26.7.1 CoreADI (adid) inside Unicorn 2.1.4 x86-64.
type MacOSADIEmu struct {
	mu            sync.Mutex
	engine        *unicorn.Engine
	hook          *unicorn.Hook
	symbols       map[uint64]string
	cells         map[string]uint64
	scratchCur    uint64
	objectCur     uint64
	heapCur       uint64
	allocs        map[uint64]macHeapAlloc
	freeBlks      []macFreeBlk
	fault         error
	runloop       bool
	listenerBlock uint64
	peerBlock     uint64
	objects       map[uint64]*macObj
	reply         map[string][]byte
	fs            *macVFS
	errnoAddr     uint64
	hostUUID      [16]byte
	closed        bool
}

func NewMacOSADIEmu(ctx context.Context, binaryPath string, restoredHostUUID *[16]byte, restoredFiles map[string][]byte) (*MacOSADIEmu, error) {
	raw, err := os.ReadFile(binaryPath)
	if err != nil {
		return nil, fmt.Errorf("read macOS CoreADI binary %s: %w", binaryPath, err)
	}
	sum := sha256.Sum256(raw)
	gotHex := hex.EncodeToString(sum[:])
	if gotHex != macosCoreADISHA256 {
		return nil, fmt.Errorf("CoreADI-26.x86_64 sha256 mismatch: got %s want %s", gotHex, macosCoreADISHA256)
	}
	img, err := parseMachOImage(raw)
	if err != nil {
		return nil, fmt.Errorf("parse CoreADI Mach-O: %w", err)
	}

	eng, err := unicorn.New(ctx)
	if err != nil {
		return nil, fmt.Errorf("create Unicorn engine for macOS CoreADI: %w", err)
	}

	m := &MacOSADIEmu{
		engine:     eng,
		symbols:    make(map[uint64]string),
		cells:      make(map[string]uint64),
		scratchCur: macScratchB,
		objectCur:  macObjectB,
		allocs:     make(map[uint64]macHeapAlloc),
		objects:    make(map[uint64]*macObj),
		fs:         newMacVFS(),
	}
	if restoredHostUUID != nil {
		m.hostUUID = *restoredHostUUID
	} else {
		_, _ = rand.Read(m.hostUUID[:])
	}
	for p, b := range restoredFiles {
		if validMacPath(p) && strings.HasPrefix(p, "/var/db/fpsd/adi/") {
			cp := make([]byte, len(b))
			copy(cp, b)
			m.fs.files[p] = cp
		}
	}

	ready := false
	defer func() {
		if !ready {
			_ = m.Close()
		}
	}()

	for _, reg := range []struct {
		addr uint64
		size uint64
	}{
		{macReturnAddr, 4096},
		{macHeapBase, macHeapSize},
		{macStackBase, macStackSize},
		{macStubBase, macStubSize},
		{macDataBase, macStubSize},
		{macScratchB, macArenaSize},
		{macObjectB, macArenaSize},
	} {
		if err := eng.MemMap(reg.addr, reg.size); err != nil {
			return nil, fmt.Errorf("map macOS ADI region %#x: %w", reg.addr, err)
		}
	}
	if err := eng.MemWrite(macReturnAddr, []byte{0xF4}); err != nil {
		return nil, err
	}

	for _, seg := range img.segments {
		if seg.name == "__PAGEZERO" || seg.size == 0 {
			continue
		}
		alignedSz := ((seg.size + 4095) / 4096) * 4096
		if err := eng.MemMap(seg.addr, alignedSz); err != nil {
			return nil, fmt.Errorf("map segment %s at %#x: %w", seg.name, seg.addr, err)
		}
		if seg.fileSize > 0 {
			if err := eng.MemWrite(seg.addr, img.raw[seg.fileOffset:seg.fileOffset+seg.fileSize]); err != nil {
				return nil, fmt.Errorf("write segment %s: %w", seg.name, err)
			}
		}
	}

	m.errnoAddr, err = m.allocScratch(8)
	if err != nil {
		return nil, err
	}
	if err := eng.MemWrite(macStubBase, bytes.Repeat([]byte{0xC3}, int(macStubSize))); err != nil {
		return nil, err
	}

	addresses := make(map[string]uint64)
	for _, bind := range img.bindings {
		name := strings.TrimLeft(bind.symbol, "_")
		addr, exists := addresses[name]
		if !exists {
			idx := uint64(len(addresses))
			if idx*16 >= macStubSize {
				return nil, errors.New("too many macOS CoreADI imports")
			}
			if macDataSymbols[name] {
				cell := macDataBase + idx*16
				if err := m.writeUint64(cell, macObjectB+idx*16); err != nil {
					return nil, err
				}
				m.cells[name] = cell
				addr = cell
			} else {
				addr = macStubBase + idx*16
				m.symbols[addr] = name
			}
			addresses[name] = addr
		}
		finalAddr := uint64(int64(addr) + bind.addend)
		if err := m.writeUint64(bind.addr, finalAddr); err != nil {
			return nil, fmt.Errorf("bind %s at %#x: %w", name, bind.addr, err)
		}
	}
	m.objectCur = macObjectB + uint64(len(addresses))*16

	m.hook, err = eng.AddCodeHook(macStubBase, macStubBase+macStubSize-1, m.dispatchImport)
	if err != nil {
		return nil, fmt.Errorf("register macOS CoreADI hook: %w", err)
	}

	if err := m.bootLocked(); err != nil {
		return nil, fmt.Errorf("boot macOS CoreADI daemon: %w", err)
	}

	log.Printf("anisette: macOS CoreADI-26 booted (segments=%d bindings=%d imports=%d restored_files=%d)",
		len(img.segments), len(img.bindings), len(addresses), len(restoredFiles))
	ready = true
	return m, nil
}

func (m *MacOSADIEmu) Close() error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return nil
	}
	m.closed = true
	var errs []error
	if m.hook != nil {
		errs = append(errs, m.hook.Close())
		m.hook = nil
	}
	if m.engine != nil {
		errs = append(errs, m.engine.Close())
		m.engine = nil
	}
	return errors.Join(errs...)
}

func (m *MacOSADIEmu) allocScratch(sz uint64) (uint64, error) {
	if sz == 0 {
		sz = 16
	}
	sz = (sz + 15) &^ 15
	if m.scratchCur+sz > macScratchB+macArenaSize {
		return 0, errors.New("macOS CoreADI scratch arena exhausted")
	}
	a := m.scratchCur
	m.scratchCur += sz
	return a, nil
}

func (m *MacOSADIEmu) allocObjectMem(sz uint64) (uint64, error) {
	if sz == 0 {
		sz = 16
	}
	sz = (sz + 15) &^ 15
	if m.objectCur+sz > macObjectB+macArenaSize {
		return 0, errors.New("macOS CoreADI object arena exhausted")
	}
	a := m.objectCur
	m.objectCur += sz
	return a, nil
}

func (m *MacOSADIEmu) newObject(obj *macObj) (uint64, error) {
	p, err := m.allocObjectMem(64)
	if err != nil {
		return 0, err
	}
	m.objects[p] = obj
	return p, nil
}

func (m *MacOSADIEmu) heapAlloc(sz, align uint64) (uint64, error) {
	if sz == 0 {
		sz = 16
	}
	if align < 16 {
		align = 16
	}
	res := (sz + align - 1) &^ (align - 1)
	for i, blk := range m.freeBlks {
		if blk.size >= res && blk.addr%align == 0 {
			addr := blk.addr
			if blk.size > res {
				m.freeBlks[i] = macFreeBlk{addr: blk.addr + res, size: blk.size - res}
			} else {
				m.freeBlks = append(m.freeBlks[:i], m.freeBlks[i+1:]...)
			}
			m.allocs[addr] = macHeapAlloc{size: sz, reserved: res}
			return addr, nil
		}
	}
	alignedCur := (m.heapCur + align - 1) &^ (align - 1)
	if alignedCur+res > macHeapSize {
		return 0, errors.New("macOS CoreADI heap exhausted")
	}
	addr := macHeapBase + alignedCur
	m.heapCur = alignedCur + res
	m.allocs[addr] = macHeapAlloc{size: sz, reserved: res}
	return addr, nil
}

func (m *MacOSADIEmu) heapFree(addr uint64) {
	if addr == 0 {
		return
	}
	a, ok := m.allocs[addr]
	if !ok {
		return
	}
	delete(m.allocs, addr)
	m.freeBlks = append(m.freeBlks, macFreeBlk{addr: addr, size: a.reserved})
}

func (m *MacOSADIEmu) readUint64(addr uint64) (uint64, error) {
	b, err := m.engine.MemRead(addr, 8)
	if err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint64(b), nil
}

func (m *MacOSADIEmu) writeUint64(addr, v uint64) error {
	var b [8]byte
	binary.LittleEndian.PutUint64(b[:], v)
	return m.engine.MemWrite(addr, b[:])
}

func (m *MacOSADIEmu) writeUint32(addr uint64, v uint32) error {
	var b [4]byte
	binary.LittleEndian.PutUint32(b[:], v)
	return m.engine.MemWrite(addr, b[:])
}

func (m *MacOSADIEmu) readCStr(addr uint64) (string, error) {
	if addr == 0 {
		return "", nil
	}
	buf := make([]byte, 0, 64)
	for len(buf) < 4096 {
		ch, err := m.engine.MemRead(addr+uint64(len(buf)), 1)
		if err != nil {
			return "", err
		}
		if ch[0] == 0 {
			return string(buf), nil
		}
		buf = append(buf, ch[0])
	}
	return "", errors.New("unterminated guest string")
}

func (m *MacOSADIEmu) arg(idx int) (uint64, error) {
	regs := [...]int{
		unicorn.RegRDI, unicorn.RegRSI, unicorn.RegRDX,
		unicorn.RegRCX, unicorn.RegR8, unicorn.RegR9,
	}
	return m.engine.RegRead(regs[idx])
}

func (m *MacOSADIEmu) setErrno(code int32) uint64 {
	_ = m.writeUint32(m.errnoAddr, uint32(code))
	return math.MaxUint64
}

func (m *MacOSADIEmu) cellValue(name string) (uint64, error) {
	c, ok := m.cells[name]
	if !ok {
		return 0, fmt.Errorf("missing data cell %s", name)
	}
	return m.readUint64(c)
}

func (m *MacOSADIEmu) dispatchImport(addr uint64, _ uint32) {
	name, ok := m.symbols[addr]
	if !ok {
		m.fail(fmt.Errorf("unknown macOS ADI import stub %#x", addr))
		return
	}
	val, setRet, err := m.handleImport(name)
	if err != nil {
		m.fail(fmt.Errorf("macOS import %s: %w", name, err))
		return
	}
	if setRet {
		if err := m.engine.RegWrite(unicorn.RegRAX, val); err != nil {
			m.fail(err)
		}
	}
}

func (m *MacOSADIEmu) fail(err error) {
	if m.fault == nil {
		m.fault = err
	}
	_ = m.engine.Stop()
}

func (m *MacOSADIEmu) handleImport(name string) (uint64, bool, error) {
	a, _ := m.arg(0)
	b, _ := m.arg(1)
	c, _ := m.arg(2)
	d, _ := m.arg(3)

	// Special control-flow imports (do not touch RAX)
	switch name {
	case "chkstk_darwin":
		return 0, false, nil
	case "CFRunLoopRun":
		m.runloop = true
		_ = m.engine.Stop()
		return 0, false, nil
	}

	// XPC / CF / SecTask / ObjC imports
	switch name {
	case "xpc_connection_create_mach_service":
		p, err := m.newObject(&macObj{kind: objListener})
		return p, true, err
	case "xpc_connection_set_event_handler":
		blkBytes, err := m.engine.MemRead(b, 48)
		if err != nil {
			return 0, false, err
		}
		p, err := m.allocObjectMem(48)
		if err != nil {
			return 0, false, err
		}
		if err := m.engine.MemWrite(p, blkBytes); err != nil {
			return 0, false, err
		}
		obj := m.objects[a]
		if obj == nil {
			return 0, false, errors.New("unknown XPC connection")
		}
		switch obj.kind {
		case objListener:
			m.listenerBlock = p
		case objPeer:
			m.peerBlock = p
		default:
			return 0, false, errors.New("invalid XPC connection kind")
		}
		return 0, true, nil
	case "xpc_get_type":
		obj := m.objects[a]
		if obj != nil && obj.kind == objDict {
			return m.cells["xpc_type_dictionary"], true, nil
		}
		return m.cells["xpc_type_error"], true, nil
	case "xpc_dictionary_create_reply":
		p, err := m.newObject(&macObj{kind: objDict, dict: make(map[string][]byte)})
		return p, true, err
	case "xpc_dictionary_get_data":
		key, err := m.readCStr(b)
		if err != nil {
			return 0, false, err
		}
		obj := m.objects[a]
		if obj == nil || obj.kind != objDict {
			return 0, false, errors.New("invalid XPC dictionary")
		}
		val, ok := obj.dict[key]
		if !ok {
			return 0, true, nil
		}
		p, err := m.allocScratch(uint64(len(val)) + 8)
		if err != nil {
			return 0, false, err
		}
		if err := m.engine.MemWrite(p, val); err != nil {
			return 0, false, err
		}
		if c != 0 {
			if err := m.writeUint64(c, uint64(len(val))); err != nil {
				return 0, false, err
			}
		}
		return p, true, nil
	case "xpc_dictionary_set_data":
		key, err := m.readCStr(b)
		if err != nil {
			return 0, false, err
		}
		data, err := m.engine.MemRead(c, d)
		if err != nil {
			return 0, false, err
		}
		obj := m.objects[a]
		if obj == nil || obj.kind != objDict {
			return 0, false, errors.New("invalid XPC reply dict")
		}
		obj.dict[key] = data
		return 0, true, nil
	case "xpc_dictionary_send_reply":
		obj := m.objects[a]
		if obj == nil || obj.kind != objDict {
			return 0, false, errors.New("invalid XPC reply")
		}
		cp := make(map[string][]byte, len(obj.dict))
		for k, v := range obj.dict {
			vc := make([]byte, len(v))
			copy(vc, v)
			cp[k] = vc
		}
		m.reply = cp
		return 0, true, nil
	case "xpc_dictionary_get_value", "xpc_dictionary_get_uint64", "xpc_dictionary_get_string":
		return 0, true, nil
	case "xpc_dictionary_get_audit_token":
		if b != 0 {
			var tok [32]byte
			vals := [8]uint32{501, 501, 0, 501, 0, 1234, 0, 0}
			for i, v := range vals {
				binary.LittleEndian.PutUint32(tok[i*4:i*4+4], v)
			}
			if err := m.engine.MemWrite(b, tok[:]); err != nil {
				return 0, false, err
			}
		}
		return 0, true, nil
	case "audit_token_to_euid":
		return 501, true, nil
	case "audit_token_to_au32":
		vals := [6]uint32{501, 501, 0, 501, 0, 1234}
		for i, v := range vals {
			p, _ := m.arg(i)
			if p != 0 {
				if err := m.writeUint32(p, v); err != nil {
					return 0, false, err
				}
			}
		}
		return 0, true, nil
	case "CFDataCreateWithBytesNoCopy":
		data, err := m.engine.MemRead(b, c)
		if err != nil {
			return 0, false, err
		}
		p, err := m.newObject(&macObj{kind: objData, data: data})
		return p, true, err
	case "CFPropertyListCreateWithData":
		obj := m.objects[b]
		if obj != nil && obj.kind == objData && len(obj.data) == 0 {
			return 0, true, nil
		}
		return 0, false, errors.New("nonempty property list unsupported")
	case "CFDataGetLength":
		obj := m.objects[a]
		if obj == nil || obj.kind != objData {
			return 0, false, errors.New("invalid CFData")
		}
		return uint64(len(obj.data)), true, nil
	case "CFDataGetBytePtr":
		obj := m.objects[a]
		if obj == nil || obj.kind != objData {
			return 0, false, errors.New("invalid CFData")
		}
		p, err := m.allocScratch(uint64(len(obj.data)))
		if err != nil {
			return 0, false, err
		}
		if len(obj.data) > 0 {
			if err := m.engine.MemWrite(p, obj.data); err != nil {
				return 0, false, err
			}
		}
		return p, true, nil
	case "CFStringCreateWithCStringNoCopy":
		s, err := m.readCStr(b)
		if err != nil {
			return 0, false, err
		}
		p, err := m.newObject(&macObj{kind: objString, str: s})
		return p, true, err
	case "CFNumberGetTypeID":
		return 22, true, nil
	case "CFStringGetTypeID":
		return 7, true, nil
	case "CFDictionaryGetTypeID":
		return 18, true, nil
	case "CFGetTypeID":
		obj := m.objects[a]
		if obj != nil && obj.kind == objString {
			return 7, true, nil
		}
		return 99, true, nil
	case "CFStringGetCString":
		obj := m.objects[a]
		if obj == nil || obj.kind != objString {
			return 0, false, errors.New("invalid CFString")
		}
		bs := append([]byte(obj.str), 0)
		if uint64(len(bs)) > c {
			return 0, true, nil
		}
		if err := m.engine.MemWrite(b, bs); err != nil {
			return 0, false, err
		}
		return 1, true, nil
	case "SecTaskCreateWithAuditToken":
		p, err := m.allocObjectMem(32)
		return p, true, err
	case "SecTaskCopyValueForEntitlement":
		obj := m.objects[b]
		if obj != nil && obj.kind == objString && (obj.str == "adi-client" || obj.str == "com.apple.private.adid") {
			p, err := m.newObject(&macObj{kind: objString, str: "1"})
			return p, true, err
		}
		v, err := m.cellValue("kCFBooleanTrue")
		return v, true, err
	case "proc_pidpath":
		const pstr = "/System/Library/PrivateFrameworks/AuthKit.framework/Support/akd\x00"
		if err := m.engine.MemWrite(b, []byte(pstr)); err != nil {
			return 0, false, err
		}
		return uint64(len(pstr) - 1), true, nil
	case "strtoul":
		s, err := m.readCStr(a)
		if err != nil {
			return 0, false, err
		}
		base := int(c)
		if base == 0 {
			base = 10
		}
		var n uint64
		var consumed uint64
		for i := 0; i < len(s); i++ {
			ch := s[i]
			var digit int = -1
			switch {
			case ch >= '0' && ch <= '9':
				digit = int(ch - '0')
			case ch >= 'a' && ch <= 'z':
				digit = int(ch-'a') + 10
			case ch >= 'A' && ch <= 'Z':
				digit = int(ch-'A') + 10
			}
			if digit < 0 || digit >= base {
				break
			}
			n = n*uint64(base) + uint64(digit)
			consumed++
		}
		if b != 0 {
			if err := m.writeUint64(b, a+consumed); err != nil {
				return 0, false, err
			}
		}
		return n, true, nil
	case "CFURLCreateFromFileSystemRepresentation":
		raw, err := m.engine.MemRead(b, c)
		if err != nil {
			return 0, false, err
		}
		p, err := m.newObject(&macObj{kind: objURL, str: string(raw)})
		return p, true, err
	case "CFURLCopyResourcePropertyForKey":
		obj := m.objects[a]
		if obj == nil || obj.kind != objURL {
			return 0, false, errors.New("invalid CFURL")
		}
		isDir := m.fs.dirs[obj.str]
		var keyName string
		for k := range m.cells {
			if cv, err := m.cellValue(k); err == nil && cv == b {
				keyName = k
				break
			}
		}
		var out uint64
		var err error
		switch keyName {
		case "kCFURLIsDirectoryKey":
			if isDir {
				out, err = m.cellValue("kCFBooleanTrue")
			} else {
				out, err = m.cellValue("kCFBooleanFalse")
			}
		case "kCFURLIsHiddenKey":
			out, err = m.cellValue("kCFBooleanFalse")
		case "kCFURLFileSecurityKey", "kCFURLTypeIdentifierKey":
			out, err = m.allocObjectMem(32)
		default:
			return 0, true, nil
		}
		if err != nil {
			return 0, false, err
		}
		if err := m.writeUint64(c, out); err != nil {
			return 0, false, err
		}
		return 1, true, nil
	case "objc_msgSend":
		sel, err := m.readCStr(b)
		if err != nil {
			return 0, false, err
		}
		switch sel {
		case "processInfo":
			p, err := m.allocObjectMem(256)
			return p, true, err
		case "operatingSystem":
			return 0x1a, true, nil
		case "isOperatingSystemAtLeastVersion:":
			return 1, true, nil
		default:
			return 0, false, fmt.Errorf("unsupported objc selector %q", sel)
		}
	}

	// Virtual filesystem & POSIX stubs
	switch name {
	case "error":
		return m.errnoAddr, true, nil
	case "open":
		p, err := m.readCStr(a)
		if err != nil {
			return 0, false, err
		}
		fd, eno := m.fs.open(p, b)
		if eno != 0 {
			return m.setErrno(eno), true, nil
		}
		return fd, true, nil
	case "close":
		if eno := m.fs.close(a); eno != 0 {
			return m.setErrno(eno), true, nil
		}
		return 0, true, nil
	case "read":
		n := c
		if n > 4*1024*1024 {
			n = 4 * 1024 * 1024
		}
		data, eno := m.fs.read(a, int(n))
		if eno != 0 {
			return m.setErrno(eno), true, nil
		}
		if len(data) > 0 {
			if err := m.engine.MemWrite(b, data); err != nil {
				return 0, false, err
			}
		}
		return uint64(len(data)), true, nil
	case "write":
		if c > 1024*1024 {
			return m.setErrno(28), true, nil
		}
		data, err := m.engine.MemRead(b, c)
		if err != nil {
			return 0, false, err
		}
		n, eno := m.fs.write(a, data)
		if eno != 0 {
			return m.setErrno(eno), true, nil
		}
		return uint64(n), true, nil
	case "ftruncate":
		if eno := m.fs.truncate(a, int(b)); eno != 0 {
			return m.setErrno(eno), true, nil
		}
		return 0, true, nil
	case "lstat$INODE64", "stat$INODE64", "fstat$INODE64":
		var st [144]byte
		var eno int32
		if name == "fstat$INODE64" {
			st, eno = m.fs.statFD(a)
		} else {
			p, err := m.readCStr(a)
			if err != nil {
				return 0, false, err
			}
			st, eno = m.fs.stat(p)
		}
		if eno != 0 {
			return m.setErrno(eno), true, nil
		}
		if err := m.engine.MemWrite(b, st[:]); err != nil {
			return 0, false, err
		}
		return 0, true, nil
	case "statfs$INODE64":
		buf := make([]byte, 2168)
		binary.LittleEndian.PutUint32(buf[0:4], 0x1000003)
		if err := m.engine.MemWrite(b, buf); err != nil {
			return 0, false, err
		}
		return 0, true, nil
	case "mkdir":
		p, err := m.readCStr(a)
		if err != nil {
			return 0, false, err
		}
		if eno := m.fs.mkdir(p); eno != 0 {
			return m.setErrno(eno), true, nil
		}
		return 0, true, nil
	case "unlink":
		p, err := m.readCStr(a)
		if err != nil {
			return 0, false, err
		}
		if eno := m.fs.unlink(p); eno != 0 {
			return m.setErrno(eno), true, nil
		}
		return 0, true, nil
	case "chmod":
		p, err := m.readCStr(a)
		if err != nil {
			return 0, false, err
		}
		if m.fs.exists(p) {
			return 0, true, nil
		}
		return m.setErrno(2), true, nil
	case "fchmod", "fcntl", "lockf", "notify_post", "CFErrorGetCode", "CFErrorGetDomain", "CSBackupIsItemExcluded":
		return 0, true, nil
	case "CFFileSecuritySetMode", "CSBackupSetItemExcluded", "CFURLSetResourcePropertyForKey":
		return 1, true, nil
	case "NSVersionOfRunTimeLibrary":
		return 0x100000000, true, nil
	case "gethostuuid":
		if err := m.engine.MemWrite(a, m.hostUUID[:]); err != nil {
			return 0, false, err
		}
		return 0, true, nil
	case "getenv":
		k, err := m.readCStr(a)
		if err != nil {
			return 0, false, err
		}
		var v string
		switch k {
		case "HOME":
			v = "/Users/aditest\x00"
		case "USER":
			v = "aditest\x00"
		case "TMPDIR":
			v = "/tmp/\x00"
		default:
			return 0, true, nil
		}
		p, err := m.allocScratch(uint64(len(v)))
		if err != nil {
			return 0, false, err
		}
		if err := m.engine.MemWrite(p, []byte(v)); err != nil {
			return 0, false, err
		}
		return p, true, nil
	}

	// Runtime/system imports
	switch name {
	case "os_transaction_create", "CFFileDescriptorCreate", "CFFileDescriptorCreateRunLoopSource":
		p, err := m.allocObjectMem(64)
		return p, true, err
	case "CFRunLoopGetMain", "CFRunLoopGetCurrent":
		p, err := m.allocObjectMem(32)
		return p, true, err
	case "os_release", "pthread_set_qos_class_self_np", "ptrace", "sched_yield",
		"os_log_type_enabled", "os_log_impl", "xpc_connection_set_target_queue",
		"xpc_connection_activate", "xpc_connection_resume", "xpc_connection_cancel",
		"xpc_transaction_begin", "xpc_transaction_end", "xpc_release",
		"kevent", "signal", "CFRunLoopAddSource", "CFFileDescriptorEnableCallBacks", "CFRelease",
		"pthread_rwlock_init", "pthread_rwlock_rdlock", "pthread_rwlock_wrlock",
		"pthread_rwlock_unlock", "pthread_rwlock_destroy":
		return 0, true, nil
	case "arc4random":
		var buf [4]byte
		_, _ = rand.Read(buf[:])
		return uint64(binary.LittleEndian.Uint32(buf[:])), true, nil
	case "arc4random_buf":
		buf := make([]byte, b)
		_, _ = rand.Read(buf)
		if len(buf) > 0 {
			if err := m.engine.MemWrite(a, buf); err != nil {
				return 0, false, err
			}
		}
		return 0, true, nil
	case "getpid":
		return 4242, true, nil
	case "getuid":
		return 501, true, nil
	case "umask":
		return 0o022, true, nil
	case "kqueue":
		return 0x34, true, nil
	case "sysconf":
		return 4096, true, nil
	case "sysctlbyname":
		if b != 0 && c != 0 {
			n, err := m.readUint64(c)
			if err == nil {
				if n > 8 {
					n = 8
				}
				_ = m.engine.MemWrite(b, make([]byte, n))
			}
		}
		return 0, true, nil
	case "mmap":
		rounded := (b + 4095) &^ 4095
		p, err := m.heapAlloc(rounded, 4096)
		if err != nil {
			return 0, false, err
		}
		if err := m.engine.MemWrite(p, make([]byte, rounded)); err != nil {
			return 0, false, err
		}
		return p, true, nil
	case "munmap":
		m.heapFree(a)
		return 0, true, nil
	case "gettimeofday":
		if a != 0 {
			now := time.Now()
			var tv [16]byte
			binary.LittleEndian.PutUint64(tv[0:8], uint64(now.Unix()))
			binary.LittleEndian.PutUint64(tv[8:16], uint64(now.Nanosecond()/1000))
			if err := m.engine.MemWrite(a, tv[:]); err != nil {
				return 0, false, err
			}
		}
		return 0, true, nil
	case "malloc":
		p, err := m.heapAlloc(a, 16)
		return p, true, err
	case "free":
		m.heapFree(a)
		return 0, true, nil
	default:
		return 0, false, fmt.Errorf("unsupported macOS CoreADI import %q", name)
	}
}

func (m *MacOSADIEmu) invokeLocked(addr uint64, args []uint64, boot bool) (uint64, error) {
	regs := [...]int{
		unicorn.RegRDI, unicorn.RegRSI, unicorn.RegRDX,
		unicorn.RegRCX, unicorn.RegR8, unicorn.RegR9,
	}
	for i, r := range regs {
		var v uint64
		if i < len(args) {
			v = args[i]
		}
		if err := m.engine.RegWrite(r, v); err != nil {
			return 0, err
		}
	}
	rsp := macStackBase + macStackSize - 4096
	if err := m.writeUint64(rsp, macReturnAddr); err != nil {
		return 0, err
	}
	if err := m.engine.RegWrite(unicorn.RegRSP, rsp); err != nil {
		return 0, err
	}
	if err := m.engine.RegWrite(ucX86RegRBP, 0); err != nil {
		return 0, err
	}
	m.fault = nil
	m.runloop = false
	if err := m.engine.StartBounded(addr, macReturnAddr, 15*time.Second, 0); err != nil {
		if m.fault != nil {
			return 0, m.fault
		}
		rip, _ := m.engine.RegRead(unicorn.RegRIP)
		return 0, fmt.Errorf("macOS CoreADI emu failed at rip=%#x: %w", rip, err)
	}
	if m.fault != nil {
		return 0, m.fault
	}
	rip, err := m.engine.RegRead(unicorn.RegRIP)
	if err != nil {
		return 0, err
	}
	if rip != macReturnAddr && !(boot && m.runloop) {
		return 0, fmt.Errorf("macOS CoreADI stopped unexpectedly at %#x", rip)
	}
	return m.engine.RegRead(unicorn.RegRAX)
}

func (m *MacOSADIEmu) invokeBlockLocked(block, arg uint64) error {
	fn, err := m.readUint64(block + 16)
	if err != nil {
		return err
	}
	_, err = m.invokeLocked(fn, []uint64{block, arg}, false)
	return err
}

func (m *MacOSADIEmu) bootLocked() error {
	pathAddr, err := m.allocScratch(32)
	if err != nil {
		return err
	}
	if err := m.engine.MemWrite(pathAddr, []byte("/usr/libexec/adid\x00")); err != nil {
		return err
	}
	argvAddr, err := m.allocScratch(16)
	if err != nil {
		return err
	}
	if err := m.writeUint64(argvAddr, pathAddr); err != nil {
		return err
	}
	if err := m.writeUint64(argvAddr+8, 0); err != nil {
		return err
	}
	if _, err := m.invokeLocked(macosCoreADIEntry, []uint64{1, argvAddr}, true); err != nil {
		return err
	}
	if !m.runloop || m.listenerBlock == 0 {
		return errors.New("adid did not reach runloop/listener")
	}
	peer, err := m.newObject(&macObj{kind: objPeer})
	if err != nil {
		return err
	}
	if err := m.invokeBlockLocked(m.listenerBlock, peer); err != nil {
		return err
	}
	if m.peerBlock == 0 {
		return errors.New("adid did not install peer event handler")
	}
	return nil
}

func (m *MacOSADIEmu) xpcCallLocked(opcode uint32, body []byte) (int32, []byte, error) {
	if m.peerBlock == 0 {
		return 0, nil, errors.New("macOS CoreADI not booted")
	}
	savedScratch := m.scratchCur
	savedObjCur := m.objectCur
	savedObjs := make(map[uint64]*macObj, len(m.objects))
	for k, v := range m.objects {
		savedObjs[k] = v
	}
	defer func() {
		m.scratchCur = savedScratch
		m.objectCur = savedObjCur
		m.objects = savedObjs
		m.reply = nil
	}()

	req := make([]byte, 12+len(body))
	binary.BigEndian.PutUint32(req[0:4], 1)
	binary.BigEndian.PutUint32(req[4:8], opcode)
	binary.BigEndian.PutUint32(req[8:12], 1)
	copy(req[12:], body)

	m.reply = nil
	msg, err := m.newObject(&macObj{
		kind: objDict,
		dict: map[string][]byte{"data": req},
	})
	if err != nil {
		return 0, nil, err
	}
	if err := m.invokeBlockLocked(m.peerBlock, msg); err != nil {
		return 0, nil, err
	}
	if m.reply == nil {
		return 0, nil, errors.New("missing XPC reply from adid")
	}
	data, ok := m.reply["data"]
	if !ok || len(data) < 4 {
		return 0, nil, errors.New("short XPC reply data from adid")
	}
	status := int32(binary.BigEndian.Uint32(data[0:4]))
	payload := make([]byte, len(data)-4)
	copy(payload, data[4:])
	return status, payload, nil
}

func pushBEVec(dst *[]byte, b []byte) {
	var l [4]byte
	binary.BigEndian.PutUint32(l[:], uint32(len(b)))
	*dst = append(*dst, l[:]...)
	*dst = append(*dst, b...)
}

func popBEVec(src *[]byte) ([]byte, error) {
	if len(*src) < 4 {
		return nil, errors.New("truncated ADI vector header")
	}
	n := int(binary.BigEndian.Uint32((*src)[0:4]))
	*src = (*src)[4:]
	if n > len(*src) {
		return nil, errors.New("truncated ADI vector body")
	}
	out := make([]byte, n)
	copy(out, (*src)[:n])
	*src = (*src)[n:]
	return out, nil
}

func (m *MacOSADIEmu) IsMachineProvisioned(dsId uint64) (bool, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	var body [8]byte
	binary.BigEndian.PutUint64(body[:], dsId)
	st, _, err := m.xpcCallLocked(opIsProvisioned, body[:])
	if err != nil {
		return false, err
	}
	if st == 0 {
		return true, nil
	}
	if st == -45061 {
		return false, nil
	}
	return false, fmt.Errorf("macOS ADI IsProvisioned returned %d", st)
}

func (m *MacOSADIEmu) StartProvisioning(dsId uint64, spim []byte) ([]byte, uint32, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	body := make([]byte, 8, 12+len(spim))
	binary.BigEndian.PutUint64(body[0:8], dsId)
	pushBEVec(&body, spim)
	st, resp, err := m.xpcCallLocked(opStartProvisioning, body)
	if err != nil {
		return nil, 0, err
	}
	if st != 0 {
		return nil, 0, fmt.Errorf("macOS ADI StartProvisioning returned %d", st)
	}
	cpim, err := popBEVec(&resp)
	if err != nil {
		return nil, 0, err
	}
	if len(resp) < 4 {
		return nil, 0, errors.New("missing session id in StartProvisioning reply")
	}
	session := binary.BigEndian.Uint32(resp[0:4])
	return cpim, session, nil
}

func (m *MacOSADIEmu) FinishProvisioning(session uint32, ptm, tk []byte) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	body := make([]byte, 4, 12+len(ptm)+len(tk))
	binary.BigEndian.PutUint32(body[0:4], session)
	pushBEVec(&body, ptm)
	pushBEVec(&body, tk)
	st, _, err := m.xpcCallLocked(opFinishProvisioning, body)
	if err != nil {
		return err
	}
	if st != 0 {
		return fmt.Errorf("macOS ADI FinishProvisioning returned %d", st)
	}
	return nil
}

func (m *MacOSADIEmu) CancelProvisioning(session uint32) {
	m.mu.Lock()
	defer m.mu.Unlock()
	var body [4]byte
	binary.BigEndian.PutUint32(body[:], session)
	_, _, _ = m.xpcCallLocked(opCancelProvisioning, body[:])
}

func (m *MacOSADIEmu) SetRouting(dsId uint64, routing uint64) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	var body [16]byte
	binary.BigEndian.PutUint64(body[0:8], dsId)
	binary.BigEndian.PutUint64(body[8:16], routing)
	st, _, err := m.xpcCallLocked(opSetRouting, body[:])
	if err != nil {
		return err
	}
	if st != 0 {
		return fmt.Errorf("macOS ADI SetRouting returned %d", st)
	}
	return nil
}

func (m *MacOSADIEmu) GetRouting(dsId uint64) (uint64, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	var body [8]byte
	binary.BigEndian.PutUint64(body[:], dsId)
	st, resp, err := m.xpcCallLocked(opGetRouting, body[:])
	if err != nil {
		return 0, err
	}
	if st != 0 {
		return 0, fmt.Errorf("macOS ADI GetRouting returned %d", st)
	}
	if len(resp) < 8 {
		return 0, errors.New("short routing response")
	}
	return binary.BigEndian.Uint64(resp[0:8]), nil
}

func (m *MacOSADIEmu) RequestOTP(dsId uint64) ([]byte, []byte, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	var body [8]byte
	binary.BigEndian.PutUint64(body[:], dsId)
	st, resp, err := m.xpcCallLocked(opRequestOTP, body[:])
	if err != nil {
		return nil, nil, err
	}
	if st != 0 {
		return nil, nil, fmt.Errorf("macOS ADI RequestOTP returned %d", st)
	}
	mid, err := popBEVec(&resp)
	if err != nil {
		return nil, nil, err
	}
	otp, err := popBEVec(&resp)
	if err != nil {
		return nil, nil, err
	}
	return mid, otp, nil
}

func (m *MacOSADIEmu) ExportState(identifier [16]byte, routing uint64) ([]byte, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	files := make(map[string]string)
	keys := make([]string, 0, len(m.fs.files))
	for p := range m.fs.files {
		if strings.HasPrefix(p, "/var/db/fpsd/adi/") {
			keys = append(keys, p)
		}
	}
	sort.Strings(keys)
	for _, p := range keys {
		files[p] = base64.StdEncoding.EncodeToString(m.fs.files[p])
	}
	st := macADIStateFile{
		Provider:     "macos-adid",
		Version:      1,
		BinarySHA256: macosCoreADISHA256,
		Identifier:   hex.EncodeToString(identifier[:]),
		HostUUID:     hex.EncodeToString(m.hostUUID[:]),
		RoutingInfo:  routing,
		Files:        files,
	}
	return json.MarshalIndent(st, "", "  ")
}

func loadMacADIState(path string) (*macADIStateFile, [16]byte, [16]byte, map[string][]byte, error) {
	var idBytes, hostBytes [16]byte
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, idBytes, hostBytes, nil, err
	}
	var st macADIStateFile
	if err := json.Unmarshal(raw, &st); err != nil {
		return nil, idBytes, hostBytes, nil, err
	}
	if st.Provider != "macos-adid" || st.BinarySHA256 != macosCoreADISHA256 {
		return nil, idBytes, hostBytes, nil, errors.New("macOS ADI state mismatch")
	}
	idDec, err := hex.DecodeString(st.Identifier)
	if err != nil || len(idDec) != 16 {
		return nil, idBytes, hostBytes, nil, errors.New("invalid state identifier")
	}
	hostDec, err := hex.DecodeString(st.HostUUID)
	if err != nil || len(hostDec) != 16 {
		return nil, idBytes, hostBytes, nil, errors.New("invalid state host_uuid")
	}
	copy(idBytes[:], idDec)
	copy(hostBytes[:], hostDec)
	files := make(map[string][]byte, len(st.Files))
	for p, enc := range st.Files {
		b, err := base64.StdEncoding.DecodeString(enc)
		if err != nil {
			return nil, idBytes, hostBytes, nil, err
		}
		files[p] = b
	}
	return &st, idBytes, hostBytes, files, nil
}

func formatUUIDUpper(b [16]byte) string {
	return strings.ToUpper(fmt.Sprintf("%08x-%04x-%04x-%04x-%012x",
		b[0:4], b[4:6], b[6:8], b[8:10], b[10:16]))
}

func sha256UpperHex(b []byte) string {
	sum := sha256.Sum256(b)
	return strings.ToUpper(hex.EncodeToString(sum[:]))
}

func parseRoutingUint(s string) uint64 {
	v, _ := strconv.ParseUint(strings.TrimSpace(s), 10, 64)
	return v
}
