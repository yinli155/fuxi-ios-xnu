// sapd serves the on-device AMS client (127.0.0.1:8099, CoreFP) and Anisette v3 client (127.0.0.1:6969, CoreADI)
// using Unicorn 2.1.4 CPU emulation inside a single shared binary.
package main

import (
	"context"
	"encoding/json"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"runtime/debug"
	"strconv"
	"sync"
	"time"

	"github.com/majd/ipatool/v2/internal/sap"
	"github.com/majd/ipatool/v2/internal/sap/assets"
	"github.com/majd/ipatool/v2/internal/sap/machine"
)

var config = sap.Config{
	SetupURL:       "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy",
	CertificateURL: "https://s.mzstatic.com/sap/setupCert.plist",
	Version:        200,
	HardwareID:     []byte{0xd0, 0x11, 0xe5, 0xeb, 0xa7, 0x8f}, // M4 Mac mini en0 MAC (D011E5EBA78F)
}

var (
	mu     sync.Mutex
	signer sap.ActionSigner
)

type kbsyncEntry struct {
	data    []byte
	expires time.Time
}

const (
	kbsyncCacheTTL    = 600 * time.Second
	kbsyncMaxCache    = 8
	maxBagImportBytes = 256 << 10
)

type bagImportResponse struct {
	OK        bool  `json:"ok"`
	FPStatus  int32 `json:"fp_status"`
	SIDBBytes int64 `json:"sidb_bytes"`
}

func scInfoDir() string {
	if dir := os.Getenv("SAPD_SCINFO_DIR"); dir != "" {
		return dir
	}
	if home := os.Getenv("HOME"); home != "" {
		return filepath.Join(home, "sc-info")
	}
	return filepath.Join(os.TempDir(), "sapd-sc-info")
}

var (
	kbsyncMu     sync.Mutex
	storeAgentMu sync.Mutex
	kbsyncCache  = make(map[uint64]kbsyncEntry)
)

func ensureStoreAgent(ctx context.Context) (int, error) {
	storeAgentMu.Lock()
	defer storeAgentMu.Unlock()
	sa, err := assets.LoadStoreAgent(ctx)
	if err != nil {
		return 0, err
	}
	return len(sa), nil
}

func get() (sap.ActionSigner, error) {
	mu.Lock()
	defer mu.Unlock()
	if signer != nil {
		return signer, nil
	}
	s, err := sap.NewSigner(context.Background(), config)
	if err != nil {
		return nil, err
	}
	signer = s
	return signer, nil
}

func drop() {
	mu.Lock()
	if signer != nil {
		_ = signer.Close()
		signer = nil
	}
	mu.Unlock()
}

func sign(body []byte) ([]byte, error) {
	s, err := get()
	if err != nil {
		return nil, err
	}
	sig, err := s.Sign(body)
	if err != nil {
		drop()
		s, err2 := get()
		if err2 != nil {
			return nil, err2
		}
		return s.Sign(body)
	}
	return sig, nil
}

func handleSign(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	body, err := io.ReadAll(r.Body)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	sig, err := sign(body)
	if err != nil {
		log.Printf("sign(%d bytes) failed: %v", len(body), err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	log.Printf("sign(%d bytes) -> signature %d bytes", len(body), len(sig))
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(sig)
}

func generateKBSync(ctx context.Context, dsid uint64) ([]byte, bool, error) {
	kbsyncMu.Lock()
	defer kbsyncMu.Unlock()

	now := time.Now()
	if ent, ok := kbsyncCache[dsid]; ok && now.Before(ent.expires) {
		return append([]byte(nil), ent.data...), true, nil
	}
	for id, ent := range kbsyncCache {
		if now.After(ent.expires) {
			delete(kbsyncCache, id)
		}
	}
	if len(kbsyncCache) >= kbsyncMaxCache {
		clear(kbsyncCache)
	}

	if _, err := ensureStoreAgent(ctx); err != nil {
		return nil, false, err
	}
	bundle, err := assets.Load(ctx)
	if err != nil {
		return nil, false, err
	}
	out, err := machine.GenerateKBSyncWithSCInfo(ctx, bundle, config.HardwareID, dsid, scInfoDir())
	bundle = assets.Bundle{}
	runtime.GC()
	debug.FreeOSMemory()
	if err != nil {
		return nil, false, err
	}

	kbsyncCache[dsid] = kbsyncEntry{
		data:    append([]byte(nil), out...),
		expires: time.Now().Add(kbsyncCacheTTL),
	}
	return out, false, nil
}

func handleKBSync(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		http.Error(w, "GET only", http.StatusMethodNotAllowed)
		return
	}
	dsidStr := r.URL.Query().Get("dsid")
	dsid, err := strconv.ParseUint(dsidStr, 10, 64)
	if err != nil || dsid == 0 {
		http.Error(w, "invalid dsid", http.StatusBadRequest)
		return
	}

	// Detach from client timeouts (28s) so an in-flight ARM64 cold Unicorn generation (~23.7s)
	// still finishes and populates the 600s cache for immediate subsequent hits.
	ctx, cancel := context.WithTimeout(context.Background(), 45*time.Second)
	defer cancel()

	data, cached, err := generateKBSync(ctx, dsid)
	if err != nil {
		log.Printf("kbsync: generation failed: %v", err)
		http.Error(w, "kbsync generation failed", http.StatusInternalServerError)
		return
	}
	log.Printf("kbsync: %d bytes (cached=%v)", len(data), cached)
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(data)
}

// importBag runs StoreAgent ImportKeybag / ImportDivBag under strict lock order
// kbsyncMu -> storeAgentMu (never acquiring mu / SAP signer lock so /sign stays isolated).
func importBag(ctx context.Context, kind string, payload []byte) (int32, int64, error) {
	kbsyncMu.Lock()
	defer kbsyncMu.Unlock()

	if _, err := ensureStoreAgent(ctx); err != nil {
		return 0, 0, err
	}
	bundle, err := assets.Load(ctx)
	if err != nil {
		return 0, 0, err
	}

	dir := scInfoDir()
	var (
		fpStatus  int32
		sidbBytes int64
	)
	switch kind {
	case "keybag":
		fpStatus, sidbBytes, err = machine.ImportKeybagWithSCInfo(ctx, bundle, config.HardwareID, payload, dir)
	case "divbag":
		fpStatus, sidbBytes, err = machine.ImportDivBagWithSCInfo(ctx, bundle, config.HardwareID, payload, dir)
	default:
		bundle = assets.Bundle{}
		return 0, 0, http.ErrNotSupported
	}
	bundle = assets.Bundle{}
	runtime.GC()
	debug.FreeOSMemory()
	if err != nil {
		return fpStatus, sidbBytes, err
	}
	if fpStatus == 0 {
		clear(kbsyncCache)
	}
	return fpStatus, sidbBytes, nil
}

func handleBagImport(kind string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "POST only", http.StatusMethodNotAllowed)
			return
		}
		body, err := io.ReadAll(io.LimitReader(r.Body, maxBagImportBytes+1))
		if err != nil {
			http.Error(w, "read failed", http.StatusBadRequest)
			return
		}
		if len(body) == 0 {
			http.Error(w, "empty payload", http.StatusBadRequest)
			return
		}
		if len(body) > maxBagImportBytes {
			http.Error(w, "payload too large", http.StatusRequestEntityTooLarge)
			return
		}

		// Align detached timeout with /kbsync (45s > ARM64 GOMAXPROCS=1 cold StoreAgent ~20-24s).
		ctx, cancel := context.WithTimeout(context.Background(), 45*time.Second)
		defer cancel()

		fpStatus, sidbBytes, err := importBag(ctx, kind, body)
		w.Header().Set("Content-Type", "application/json")
		if err != nil {
			log.Printf("%s/import: %d bytes runtime error: %v", kind, len(body), err)
			w.WriteHeader(http.StatusServiceUnavailable)
			_ = json.NewEncoder(w).Encode(bagImportResponse{
				OK:        false,
				FPStatus:  fpStatus,
				SIDBBytes: sidbBytes,
			})
			return
		}
		ok := fpStatus == 0
		if !ok {
			log.Printf("%s/import: %d bytes -> fp_status=%d sidb_bytes=%d", kind, len(body), fpStatus, sidbBytes)
			w.WriteHeader(http.StatusUnprocessableEntity)
		} else {
			log.Printf("%s/import: %d bytes -> ok fp_status=0 sidb_bytes=%d", kind, len(body), sidbBytes)
			w.WriteHeader(http.StatusOK)
		}
		_ = json.NewEncoder(w).Encode(bagImportResponse{
			OK:        ok,
			FPStatus:  fpStatus,
			SIDBBytes: sidbBytes,
		})
	}
}

func handleHealth(w http.ResponseWriter, r *http.Request) {
	mu.Lock()
	ready := signer != nil
	mu.Unlock()
	w.Header().Set("Content-Type", "text/plain")
	if ready {
		_, _ = io.WriteString(w, "ready\n")
	} else {
		_, _ = io.WriteString(w, "initializing\n")
	}
}

func main() {
	log.SetOutput(os.Stderr)
	if exe, err := os.Executable(); err == nil {
		home := filepath.Join(filepath.Dir(exe), "sapd-home")
		if _, err := os.Stat(filepath.Join(home, "Library", "Caches", "ipatool", "sap")); err == nil {
			os.Setenv("HOME", home)
		}
	}
	scDir := scInfoDir()
	if err := os.MkdirAll(scDir, 0o700); err != nil {
		log.Printf("warning: create sc-info dir failed: %v", err)
	} else {
		_ = os.Chmod(scDir, 0o700)
		log.Printf("sapd: sc-info dir=%s", scDir)
	}

	// Port 127.0.0.1:6969 is now owned by native C++20 /redwood/bin/redwood_anisetted
	// (nx789j-hakios-ios26 Wave 30 architecture: GrandSlam + Store V1.5 + per-DSID Store V1 + kbsync + FairPlay).
	// Legacy Unicorn CoreADI-26 :6969 listener stays off by default to prevent port collision;
	// set SAPD_ENABLE_LEGACY_ANISETTE=1 only for explicit fallback debugging.
	if os.Getenv("SAPD_ENABLE_LEGACY_ANISETTE") == "1" {
		startAnisetteServer()
	} else {
		log.Printf("sapd: legacy :6969 anisette disabled (delegated to redwood_anisetted)")
	}

	// Warm SAP CoreFP signer in background (127.0.0.1:8099).
	go func() {
		if _, err := get(); err != nil {
			log.Printf("warning: initial signer setup failed (will retry on first request): %v", err)
		} else {
			log.Printf("sapd: signer ready")
		}
	}()

	// Warm StoreAgent asset (2.46 MiB) asynchronously into persistent sapd-home cache so first /kbsync stays fast.
	// Serialized via storeAgentMu so startup warm and first /kbsync never download OSXUpd10.9.pkg concurrently.
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
		defer cancel()
		if n, err := ensureStoreAgent(ctx); err != nil {
			log.Printf("warning: StoreAgent asset warm failed (will retry on first /kbsync): %v", err)
		} else {
			log.Printf("sapd: StoreAgent asset ready (%d bytes)", n)
		}
	}()

	mux := http.NewServeMux()
	mux.HandleFunc("/sign", handleSign)
	mux.HandleFunc("/kbsync", handleKBSync)
	mux.HandleFunc("/keybag/import", handleBagImport("keybag"))
	mux.HandleFunc("/divbag/import", handleBagImport("divbag"))
	mux.HandleFunc("/trade/sms/send", handleTradeSMSSend)
	mux.HandleFunc("/trade/sms/exchange", handleTradeSMSExchange)
	mux.HandleFunc("/health", handleHealth)
	addr := os.Getenv("SAPD_ADDR")
	if addr == "" {
		addr = "127.0.0.1:8099"
	}
	log.Printf("sapd: listening on %s", addr)
	log.Fatal(http.ListenAndServe(addr, mux))
}
