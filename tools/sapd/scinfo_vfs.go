package machine

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"syscall"

	"github.com/majd/ipatool/v2/internal/sap/assets"
)

const (
	storeAgentImportKeybag = storeAgentBase + 0x0d5ce0
	storeAgentImportDivBag = storeAgentBase + 0x0cdea0

	guestSCInfoPrefix = "/Users/Shared/SC Info"
	maxBagImportBytes = 256 << 10 // 256 KiB hard ceiling
	darwinMaxPathLen  = 1024      // Darwin MAXPATHLEN for fcntl(F_GETPATH)
)

func formatGuestFGetPath(p string) ([]byte, bool) {
	if p == "" {
		p = guestSCInfoPrefix + "/.sid.lockFile"
	}
	if len(p) >= darwinMaxPathLen {
		return nil, false
	}
	buf := make([]byte, len(p)+1)
	copy(buf, p)
	return buf, true
}

type scInfoVFS struct {
	rootDir string
	nextFD  uint64
	files   map[uint64]*os.File
	paths   map[uint64]string
}

func newSCInfoVFS(rootDir string) (*scInfoVFS, error) {
	if rootDir == "" {
		return nil, errors.New("empty sc-info root directory")
	}
	absRoot, err := filepath.Abs(rootDir)
	if err != nil {
		return nil, fmt.Errorf("resolve sc-info root: %w", err)
	}
	if err := os.MkdirAll(absRoot, 0o700); err != nil {
		return nil, fmt.Errorf("create sc-info root: %w", err)
	}
	_ = os.Chmod(absRoot, 0o700)
	if realRoot, err := filepath.EvalSymlinks(absRoot); err == nil {
		absRoot = realRoot
	}
	return &scInfoVFS{
		rootDir: absRoot,
		nextFD:  10,
		files:   make(map[uint64]*os.File),
		paths:   make(map[uint64]string),
	}, nil
}

func (v *scInfoVFS) closeAll() {
	for fd, f := range v.files {
		_ = f.Close()
		delete(v.files, fd)
		delete(v.paths, fd)
	}
}

// verifyNoSymlinkEscape ensures no existing component under absRoot is a symlink
// and that the deepest existing ancestor resolves inside realRoot.
func verifyNoSymlinkEscape(absRoot, rel string) bool {
	if _, err := os.Lstat(absRoot); err != nil {
		// Root does not yet exist on disk (e.g. purely lexical unit test); lexical check suffices.
		return os.IsNotExist(err)
	}
	realRoot, err := filepath.EvalSymlinks(absRoot)
	if err != nil {
		return false
	}
	if rel == "." || rel == "" {
		return true
	}
	parts := strings.Split(filepath.ToSlash(rel), "/")
	cur := realRoot
	for _, part := range parts {
		if part == "" || part == "." {
			continue
		}
		if part == ".." {
			return false
		}
		cur = filepath.Join(cur, part)
		fi, err := os.Lstat(cur)
		if err != nil {
			if os.IsNotExist(err) {
				// Remaining tail components do not exist yet; current parent already verified inside realRoot.
				return true
			}
			return false
		}
		if fi.Mode()&os.ModeSymlink != 0 {
			return false
		}
		resolved, err := filepath.EvalSymlinks(cur)
		if err != nil {
			return false
		}
		checkedRel, err := filepath.Rel(realRoot, resolved)
		if err != nil || checkedRel == ".." || strings.HasPrefix(checkedRel, ".."+string(filepath.Separator)) {
			return false
		}
	}
	return true
}

// SanitizeGuestSCInfoPath maps a guest path under /Users/Shared/SC Info into
// rootDir and rejects traversal, NUL bytes, symlink escape, or paths outside the SC Info root.
func SanitizeGuestSCInfoPath(rootDir, guestPath string) (string, bool) {
	if rootDir == "" || guestPath == "" || strings.IndexByte(guestPath, 0) >= 0 {
		return "", false
	}
	cleanGuest := filepath.Clean(guestPath)
	var rel string
	if cleanGuest == guestSCInfoPrefix {
		rel = "."
	} else if strings.HasPrefix(cleanGuest, guestSCInfoPrefix+"/") {
		rel = strings.TrimPrefix(cleanGuest, guestSCInfoPrefix+"/")
	} else {
		return "", false
	}

	absRoot, err := filepath.Abs(rootDir)
	if err != nil {
		return "", false
	}
	target := filepath.Join(absRoot, rel)
	checkedRel, err := filepath.Rel(absRoot, target)
	if err != nil || checkedRel == ".." || strings.HasPrefix(checkedRel, ".."+string(filepath.Separator)) {
		return "", false
	}
	if !verifyNoSymlinkEscape(absRoot, checkedRel) {
		return "", false
	}
	return target, true
}

func (v *scInfoVFS) mapPath(guestPath string) (string, bool) {
	return SanitizeGuestSCInfoPath(v.rootDir, guestPath)
}

func darwinFlagsToOS(df uint64) int {
	var flags int
	switch df & 3 {
	case 0:
		flags = os.O_RDONLY
	case 1:
		flags = os.O_WRONLY
	case 2:
		flags = os.O_RDWR
	}
	if df&0x0008 != 0 {
		flags |= os.O_APPEND
	}
	if df&0x0200 != 0 {
		flags |= os.O_CREATE
	}
	if df&0x0400 != 0 {
		flags |= os.O_TRUNC
	}
	if df&0x0800 != 0 {
		flags |= os.O_EXCL
	}
	return flags
}

func (s *shims) setGuestErrno(e uint32) {
	if s.errno != 0 {
		_ = s.writeUint32(s.errno, e)
	}
}

func writeDarwinStat64Buf(s *shims, addr uint64, fi os.FileInfo) error {
	var buf [144]byte
	mode := uint16(fi.Mode().Perm())
	if fi.IsDir() {
		mode |= 0o040000
	} else {
		mode |= 0o100000
	}
	binary.LittleEndian.PutUint32(buf[0:4], 1)    // st_dev
	binary.LittleEndian.PutUint16(buf[4:6], mode) // st_mode
	binary.LittleEndian.PutUint16(buf[6:8], 1)    // st_nlink
	ino := uint64(1000)
	if st, ok := fi.Sys().(*syscall.Stat_t); ok {
		ino = uint64(st.Ino)
	}
	binary.LittleEndian.PutUint64(buf[8:16], ino) // st_ino
	binary.LittleEndian.PutUint32(buf[16:20], 0)  // st_uid
	binary.LittleEndian.PutUint32(buf[20:24], 0)  // st_gid
	mt := fi.ModTime()
	for _, off := range []int{32, 48, 64, 80} {
		binary.LittleEndian.PutUint64(buf[off:off+8], uint64(mt.Unix()))
		binary.LittleEndian.PutUint64(buf[off+8:off+16], uint64(mt.Nanosecond()))
	}
	sz := fi.Size()
	if sz < 0 {
		sz = 0
	}
	binary.LittleEndian.PutUint64(buf[96:104], uint64(sz))
	binary.LittleEndian.PutUint64(buf[104:112], uint64((sz+511)/512))
	binary.LittleEndian.PutUint32(buf[112:116], 4096) // st_blksize
	return s.engine.MemWrite(addr, buf[:])
}

func (s *shims) installSCInfoVFS(vfs *scInfoVFS) error {
	vfsOpen := func() error {
		pathAddr, err := s.argument(0)
		if err != nil {
			return err
		}
		flags, err := s.argument(1)
		if err != nil {
			return err
		}
		path, err := s.readCString(pathAddr)
		if err != nil {
			return err
		}
		if path == icxsPath {
			s.icxsOffset = 0
			return s.setResult(coreFPFile)
		}
		hostPath, ok := vfs.mapPath(path)
		if !ok {
			s.setGuestErrno(2) // ENOENT
			return s.returnMinusOne()
		}
		f, err := os.OpenFile(hostPath, darwinFlagsToOS(flags)|syscall.O_NOFOLLOW, 0o600)
		if err != nil {
			if os.IsNotExist(err) {
				s.setGuestErrno(2)
			} else if os.IsExist(err) {
				s.setGuestErrno(17)
			} else {
				s.setGuestErrno(13)
			}
			return s.returnMinusOne()
		}
		fd := vfs.nextFD
		vfs.nextFD++
		vfs.files[fd] = f
		vfs.paths[fd] = path
		return s.setResult(fd)
	}

	vfsRead := func() error {
		fd, _ := s.argument(0)
		bufAddr, _ := s.argument(1)
		req, _ := s.argument(2)
		if fd == coreFPFile {
			return s.read()
		}
		f, ok := vfs.files[fd]
		if !ok {
			s.setGuestErrno(9) // EBADF
			return s.returnMinusOne()
		}
		size, err := checkedSize(req)
		if err != nil {
			return err
		}
		buf := make([]byte, size)
		n, err := f.Read(buf)
		if err != nil && err != io.EOF {
			s.setGuestErrno(5) // EIO
			return s.returnMinusOne()
		}
		if n > 0 {
			if err := s.engine.MemWrite(bufAddr, buf[:n]); err != nil {
				return err
			}
		}
		return s.setResult(uint64(n))
	}

	vfsWrite := func() error {
		fd, _ := s.argument(0)
		bufAddr, _ := s.argument(1)
		req, _ := s.argument(2)
		f, ok := vfs.files[fd]
		if !ok {
			s.setGuestErrno(9)
			return s.returnMinusOne()
		}
		size, err := checkedSize(req)
		if err != nil {
			return err
		}
		data, err := s.engine.MemRead(bufAddr, uint64(size))
		if err != nil {
			return err
		}
		n, err := f.Write(data)
		if err != nil {
			s.setGuestErrno(5)
			return s.returnMinusOne()
		}
		return s.setResult(uint64(n))
	}

	vfsClose := func() error {
		fd, _ := s.argument(0)
		if fd == coreFPFile {
			return s.setResult(0)
		}
		if f, ok := vfs.files[fd]; ok {
			_ = f.Close()
			delete(vfs.files, fd)
			delete(vfs.paths, fd)
		}
		return s.setResult(0)
	}

	vfsLseek := func() error {
		fd, _ := s.argument(0)
		off, _ := s.argument(1)
		whence, _ := s.argument(2)
		f, ok := vfs.files[fd]
		if !ok {
			s.setGuestErrno(9)
			return s.returnMinusOne()
		}
		pos, err := f.Seek(int64(off), int(whence))
		if err != nil {
			s.setGuestErrno(22)
			return s.returnMinusOne()
		}
		return s.setResult(uint64(pos))
	}

	vfsFtruncate := func() error {
		fd, _ := s.argument(0)
		length, _ := s.argument(1)
		f, ok := vfs.files[fd]
		if !ok {
			s.setGuestErrno(9)
			return s.returnMinusOne()
		}
		if err := f.Truncate(int64(length)); err != nil {
			s.setGuestErrno(22)
			return s.returnMinusOne()
		}
		return s.setResult(0)
	}

	vfsStat := func() error {
		pathAddr, _ := s.argument(0)
		statAddr, _ := s.argument(1)
		path, err := s.readCString(pathAddr)
		if err != nil {
			return err
		}
		hostPath, ok := vfs.mapPath(path)
		if !ok {
			s.setGuestErrno(2)
			return s.returnMinusOne()
		}
		fi, err := os.Lstat(hostPath)
		if err != nil {
			s.setGuestErrno(2)
			return s.returnMinusOne()
		}
		if err := writeDarwinStat64Buf(s, statAddr, fi); err != nil {
			return err
		}
		return s.setResult(0)
	}

	vfsFstat := func() error {
		fd, _ := s.argument(0)
		statAddr, _ := s.argument(1)
		f, ok := vfs.files[fd]
		if !ok {
			s.setGuestErrno(9)
			return s.returnMinusOne()
		}
		fi, err := f.Stat()
		if err != nil {
			s.setGuestErrno(9)
			return s.returnMinusOne()
		}
		if err := writeDarwinStat64Buf(s, statAddr, fi); err != nil {
			return err
		}
		return s.setResult(0)
	}

	vfsStatfs := func() error {
		bufAddr, _ := s.argument(1)
		var buf [2168]byte
		binary.LittleEndian.PutUint32(buf[0:4], 4096)    // f_bsize
		binary.LittleEndian.PutUint32(buf[4:8], 4096)    // f_iosize
		binary.LittleEndian.PutUint64(buf[8:16], 100000) // f_blocks
		binary.LittleEndian.PutUint64(buf[16:24], 50000) // f_bfree
		binary.LittleEndian.PutUint64(buf[24:32], 50000) // f_bavail
		copy(buf[64:], "hfs")
		copy(buf[80:], "/")
		if bufAddr != 0 {
			_ = s.engine.MemWrite(bufAddr, buf[:])
		}
		return s.setResult(0)
	}

	vfsUnlink := func() error {
		pathAddr, _ := s.argument(0)
		path, err := s.readCString(pathAddr)
		if err != nil {
			return err
		}
		hostPath, ok := vfs.mapPath(path)
		if !ok {
			s.setGuestErrno(2)
			return s.returnMinusOne()
		}
		if err := os.Remove(hostPath); err != nil {
			s.setGuestErrno(2)
			return s.returnMinusOne()
		}
		return s.setResult(0)
	}

	vfsMkdir := func() error {
		pathAddr, _ := s.argument(0)
		path, err := s.readCString(pathAddr)
		if err != nil {
			return err
		}
		hostPath, ok := vfs.mapPath(path)
		if !ok {
			s.setGuestErrno(13)
			return s.returnMinusOne()
		}
		if err := os.MkdirAll(hostPath, 0o700); err != nil {
			s.setGuestErrno(13)
			return s.returnMinusOne()
		}
		return s.setResult(0)
	}

	vfsRename := func() error {
		oldAddr, _ := s.argument(0)
		newAddr, _ := s.argument(1)
		oldPath, err := s.readCString(oldAddr)
		if err != nil {
			return err
		}
		newPath, err := s.readCString(newAddr)
		if err != nil {
			return err
		}
		oldHost, ok1 := vfs.mapPath(oldPath)
		newHost, ok2 := vfs.mapPath(newPath)
		if !ok1 || !ok2 {
			s.setGuestErrno(13)
			return s.returnMinusOne()
		}
		if err := os.Rename(oldHost, newHost); err != nil {
			s.setGuestErrno(2)
			return s.returnMinusOne()
		}
		return s.setResult(0)
	}

	vfsFcntl := func() error {
		fd, _ := s.argument(0)
		cmd, _ := s.argument(1)
		arg, _ := s.argument(2)
		if cmd == 50 && arg != 0 { // Darwin F_GETPATH (MAXPATHLEN = 1024)
			buf, ok := formatGuestFGetPath(vfs.paths[fd])
			if !ok {
				s.setGuestErrno(63) // ENAMETOOLONG
				return s.returnMinusOne()
			}
			if err := s.engine.MemWrite(arg, buf); err != nil {
				return err
			}
		}
		return s.setResult(0)
	}

	vfsGestalt := func() error {
		sel, _ := s.argument(0)
		respPtr, _ := s.argument(1)
		var val uint32 = 0x1095 // 10.9.5
		switch sel {
		case 0x73797331: // 'sys1'
			val = 10
		case 0x73797332: // 'sys2'
			val = 9
		case 0x73797333: // 'sys3'
			val = 5
		}
		if respPtr != 0 {
			_ = s.writeUint32(respPtr, val)
		}
		return s.setResult(0)
	}

	vfsZero := func() error {
		return s.setResult(0)
	}

	overrides := []struct {
		names   []string
		handler shimHandler
	}{
		{[]string{"_open", "_open$UNIX2003"}, vfsOpen},
		{[]string{"_read", "_read$UNIX2003"}, vfsRead},
		{[]string{"_write", "_write$UNIX2003"}, vfsWrite},
		{[]string{"_close", "_close$UNIX2003"}, vfsClose},
		{[]string{"_lseek"}, vfsLseek},
		{[]string{"_ftruncate"}, vfsFtruncate},
		{[]string{"_stat", "_stat$INODE64"}, vfsStat},
		{[]string{"_lstat", "_lstat$INODE64"}, vfsStat},
		{[]string{"_fstat", "_fstat$INODE64"}, vfsFstat},
		{[]string{"_statfs", "_statfs$INODE64"}, vfsStatfs},
		{[]string{"_unlink"}, vfsUnlink},
		{[]string{"_mkdir"}, vfsMkdir},
		{[]string{"_rename"}, vfsRename},
		{[]string{"_fcntl", "_fcntl$UNIX2003"}, vfsFcntl},
		{[]string{"_Gestalt"}, vfsGestalt},
		{[]string{"_FSPathMakeRef", "_FSGetCatalogInfo", "_FSSetCatalogInfo", "_FSPathMakeRefWithOptions"}, vfsZero},
		{[]string{"_lockf", "_lockf$UNIX2003", "_fsync", "_fsync$UNIX2003", "_chmod", "_chmod$UNIX2003", "_chown", "_fchmod"}, vfsZero},
	}

	for _, ov := range overrides {
		for _, name := range ov.names {
			if addr, ok := s.symbols[name]; ok {
				s.entries[addr] = shimEntry{name: name, handler: ov.handler}
			} else {
				if _, err := s.addFunction(name, ov.handler); err != nil {
					return err
				}
			}
		}
	}
	return nil
}

func openStoreAgentWithSCInfo(ctx context.Context, bundle assets.Bundle, hardwareID []byte, scInfoDir string) (*Machine, uint32, *scInfoVFS, error) {
	image, err := assets.LoadStoreAgent(ctx)
	if err != nil {
		return nil, 0, nil, fmt.Errorf("load StoreAgent asset: %w", err)
	}
	hardware, err := hardwareBlock(hardwareID)
	if err != nil {
		return nil, 0, nil, err
	}
	var vfs *scInfoVFS
	if scInfoDir != "" {
		vfs, err = newSCInfoVFS(scInfoDir)
		if err != nil {
			return nil, 0, nil, err
		}
	}

	guest, exports, err := openRuntime(ctx, bundle, runtimeOptions{
		extraImages: []imageSpec{{name: "storeagent", data: image, base: storeAgentBase}},
		shims: shimOptions{
			zeroReturnAliases: storeAgentZeroReturnAliases,
		},
	})
	if err != nil {
		if vfs != nil {
			vfs.closeAll()
		}
		return nil, 0, nil, fmt.Errorf("open StoreAgent runtime: %w", err)
	}
	if vfs != nil {
		if err := guest.services.installSCInfoVFS(vfs); err != nil {
			vfs.closeAll()
			_ = guest.Close()
			return nil, 0, nil, fmt.Errorf("install SC Info VFS: %w", err)
		}
	}
	guest.entry.dispose = exports["_jEHf8Xzsv8K"]

	agent := &StoreAgent{guest: guest}
	globalCtx, err := agent.initializeGlobal(hardware)
	if err != nil {
		if vfs != nil {
			vfs.closeAll()
		}
		_ = guest.Close()
		return nil, 0, nil, fmt.Errorf("StoreAgent GlobalInit: %w", err)
	}
	return guest, globalCtx, vfs, nil
}

func sidbFileSize(scInfoDir string) int64 {
	if scInfoDir == "" {
		return 0
	}
	fi, err := os.Stat(filepath.Join(scInfoDir, "SC Info.sidb"))
	if err != nil {
		return 0
	}
	return fi.Size()
}

// GenerateKBSyncWithSCInfo generates a FairPlay kbsync payload using StoreAgent
// backed by a persistent writable SC Info directory when scInfoDir is non-empty.
func GenerateKBSyncWithSCInfo(ctx context.Context, bundle assets.Bundle, hardwareID []byte, dsid uint64, scInfoDir string) ([]byte, error) {
	if scInfoDir == "" {
		return GenerateKBSync(ctx, bundle, hardwareID, dsid)
	}
	guest, globalCtx, vfs, err := openStoreAgentWithSCInfo(ctx, bundle, hardwareID, scInfoDir)
	if err != nil {
		return nil, err
	}
	defer func() {
		if vfs != nil {
			vfs.closeAll()
		}
		_ = guest.Close()
	}()
	return guest.generateKBSync(storeAgentKBSyncEntry, globalCtx, dsid)
}

func importBagWithSCInfo(ctx context.Context, entry uint64, bundle assets.Bundle, hardwareID []byte, payload []byte, scInfoDir string) (int32, int64, error) {
	if len(payload) == 0 || len(payload) > maxBagImportBytes {
		return 0, 0, fmt.Errorf("invalid bag payload length: %d", len(payload))
	}
	if scInfoDir == "" {
		return 0, 0, errors.New("scInfoDir is required for bag import")
	}
	guest, globalCtx, vfs, err := openStoreAgentWithSCInfo(ctx, bundle, hardwareID, scInfoDir)
	if err != nil {
		return 0, 0, err
	}
	defer func() {
		if vfs != nil {
			vfs.closeAll()
		}
		_ = guest.Close()
	}()

	guest.beginCall()
	defer guest.clearScratch()
	bufAddr, err := guest.scratch(payload, uint64(len(payload)))
	if err != nil {
		return 0, 0, err
	}
	status, err := guest.invoke(entry, uint64(globalCtx), bufAddr, uint64(len(payload)))
	if err != nil {
		return 0, sidbFileSize(scInfoDir), err
	}
	return int32(status), sidbFileSize(scInfoDir), nil
}

// ImportKeybagWithSCInfo invokes OS X 10.9 StoreAgent ImportKeybag (0x0d5ce0)
// against the persistent scInfoDir and returns the FairPlay status code and
// on-disk SC Info.sidb byte size.
func ImportKeybagWithSCInfo(ctx context.Context, bundle assets.Bundle, hardwareID []byte, keybag []byte, scInfoDir string) (int32, int64, error) {
	return importBagWithSCInfo(ctx, storeAgentImportKeybag, bundle, hardwareID, keybag, scInfoDir)
}

// ImportDivBagWithSCInfo invokes OS X 10.9 StoreAgent ImportDivBag (0x0cdea0)
// against the persistent scInfoDir and returns the FairPlay status code and
// on-disk SC Info.sidb byte size.
func ImportDivBagWithSCInfo(ctx context.Context, bundle assets.Bundle, hardwareID []byte, divbag []byte, scInfoDir string) (int32, int64, error) {
	return importBagWithSCInfo(ctx, storeAgentImportDivBag, bundle, hardwareID, divbag, scInfoDir)
}
