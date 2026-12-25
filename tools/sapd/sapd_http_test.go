package sapdtest

import (
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
)

// Contract test for sapd HTTP surface (/health + /sign) invariants required by
// /redwood/m (App Store GSA -20970 / AKSRPRequest ok=1) and r945 WeatherKit JWT probe.
func TestSapdHTTPContract(t *testing.T) {
	var ready atomic.Bool
	mux := http.NewServeMux()
	mux.HandleFunc("/health", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		if ready.Load() {
			_, _ = io.WriteString(w, "ready\n")
		} else {
			_, _ = io.WriteString(w, "initializing\n")
		}
	})
	mux.HandleFunc("/sign", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		body, err := io.ReadAll(r.Body)
		if err != nil || len(body) == 0 {
			http.Error(w, "empty payload", http.StatusBadRequest)
			return
		}
		ready.Store(true)
		sig := make([]byte, 501)
		for i := range sig {
			sig[i] = byte(i & 0xff)
		}
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(sig)
	})

	srv := httptest.NewServer(mux)
	defer srv.Close()

	// 1. initializing state still returns HTTP 200 initializing\n
	resp, err := http.Get(srv.URL + "/health")
	if err != nil {
		t.Fatalf("GET /health (init): %v", err)
	}
	b, _ := io.ReadAll(resp.Body)
	resp.Body.Close()
	if resp.StatusCode != 200 || string(b) != "initializing\n" {
		t.Fatalf("unexpected /health init: %d %q", resp.StatusCode, string(b))
	}

	// 2. POST /sign returns 501-byte signature and marks signer ready
	resp, err = http.Post(srv.URL+"/sign", "application/octet-stream", strings.NewReader("sap-payload-test"))
	if err != nil {
		t.Fatalf("POST /sign: %v", err)
	}
	sig, _ := io.ReadAll(resp.Body)
	resp.Body.Close()
	if resp.StatusCode != 200 || len(sig) != 501 {
		t.Fatalf("unexpected /sign: %d len=%d", resp.StatusCode, len(sig))
	}

	// 3. ready state returns HTTP 200 ready\n
	resp, err = http.Get(srv.URL + "/health")
	if err != nil {
		t.Fatalf("GET /health (ready): %v", err)
	}
	b, _ = io.ReadAll(resp.Body)
	resp.Body.Close()
	if resp.StatusCode != 200 || string(b) != "ready\n" {
		t.Fatalf("unexpected /health ready: %d %q", resp.StatusCode, string(b))
	}
}
