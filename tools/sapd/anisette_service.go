// On-device Anisette v3 HTTP server (127.0.0.1:6969) powered by Unicorn 2.1.4.
// Prefers macOS 26.7.1 CoreADI (adid, CoreADI-26.x86_64) which passes Apple's post-Oct-2026
// GrandSlam SRP authentication without -80045/-22410, falling back to Android libCoreADI.so if absent.
package main

import (
	"archive/zip"
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"encoding/xml"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"net/http/cookiejar"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"howett.net/plist"
)

const (
	anisetteDefaultAddr = "127.0.0.1:6969"
	anisetteDefaultHome = "/private/var/anisette-home"
	anisetteOTPCacheTTL = 4 * time.Second
	anisetteDSID        = ^uint64(1) // -2 as uint64 (GSA)
	amdDSID             = ^uint64(0) // -1 as uint64 (AMS/iTunes Provisioned AMD)
	amdVerifyURL        = "https://auth.itunes.apple.com/auth/v1/otp/1.5/verify"
	amdFinishURL        = "https://auth.itunes.apple.com/auth/v1/otp/1.5/finish"
	amdUserAgent        = "AppStore/3.0 iOS/16.5 model/iPhone10,3 hwp/t8015 build/20F66 (6; dt:154)"
	amdDefaultGUID      = "d6ca5f8da676e44a1ed9455d72d070481d33dd9e"
	appleMusicAPKURL    = "https://apps.mzstatic.com/content/android-apple-music-apk/applemusic.apk"
	androidClientInfo   = "<Pixel 8><Android; 14; UQ1A.240205.004><com.apple.AuthKit/1 (com.apple.android.music/4.9.6)>"
	androidUserAgent    = "akd/1.0 CFNetwork/808.1.4"
)

type anisetteDevice struct {
	UUID         string `json:"UUID"`
	ClientInfo   string `json:"clientInfo"`
	UserAgent    string `json:"userAgent,omitempty"`
	Identifier   string `json:"identifier"`
	LocalUUID    string `json:"localUUID"`
	SerialNumber string `json:"serialNumber,omitempty"`
	RoutingInfo  uint64 `json:"routingInfo,omitempty"`
}

type anisetteService struct {
	mu       sync.Mutex
	homeDir  string
	backend  string // "macos" or "android"
	macEmu   *MacOSADIEmu
	macID    [16]byte
	andEmu   *ADIEmu
	dev      anisetteDevice
	urlBag   map[string]string
	client   *http.Client
	ready      bool
	lastErr    string
	otpCache     map[string]string
	otpCacheAt   time.Time
	otpCacheWall time.Time
	amdCache     map[string]string
	amdCacheAt   time.Time
	amdCacheWall time.Time
}

func newAnisetteService() *anisetteService {
	home := os.Getenv("ANISETTE_HOME")
	if home == "" {
		home = anisetteDefaultHome
	}
	return &anisetteService{
		homeDir: home,
		urlBag:  make(map[string]string),
	}
}

func randomUUIDv4Upper() string {
	var b [16]byte
	_, _ = rand.Read(b[:])
	b[6] = (b[6] & 0x0f) | 0x40
	b[8] = (b[8] & 0x3f) | 0x80
	return strings.ToUpper(fmt.Sprintf("%08x-%04x-%04x-%04x-%012x",
		b[0:4], b[4:6], b[6:8], b[8:10], b[10:16]))
}

func randomHex(nBytes int, upper bool) string {
	b := make([]byte, nBytes)
	_, _ = rand.Read(b)
	s := hex.EncodeToString(b)
	if upper {
		return strings.ToUpper(s)
	}
	return strings.ToLower(s)
}

const (
	appleSerialWeekAlphabet = "123456789CDFGHJKLMNPQRSTVWXYZ"
	appleSerialBase34       = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"
)

// Real Apple MacBookPro16,2 (13-inch, 2020, Four Thunderbolt 3 ports) EEEE model codes.
var macBookPro162EEEECodes = []string{
	"ML7H", "ML7J", "ML7L", "ML7K", "ML87", "ML86", "ML85", "ML7M", "ML88",
}

func isValidAppleSerial(s string) bool {
	if len(s) != 12 {
		return false
	}
	if s[0] < 'A' || s[0] > 'Z' {
		return false
	}
	for i := 0; i < len(s); i++ {
		if !strings.ContainsRune(appleSerialBase34, rune(s[i])) {
			return false
		}
	}
	return true
}

// deriveMacBookPro162Serial deterministically derives a device-unique, Apple-spec
// 12-character MacBookPro16,2 serial number (C02 + 2020 half-year + valid week +
// 3 base34 unique chars + 4-char EEEE code) so setup.icloud.com never sees the
// globally rate-limited placeholder "0".
func deriveMacBookPro162Serial(seed []byte) string {
	h := sha256.New()
	h.Write([]byte("hakios-mbp162-srl-v1:"))
	if len(seed) > 0 {
		h.Write(seed)
	} else {
		var rnd [16]byte
		_, _ = rand.Read(rnd[:])
		h.Write(rnd[:])
	}
	sum := h.Sum(nil)

	halfYear := byte('C')
	if sum[0]&1 == 1 {
		halfYear = 'D'
	}
	week := appleSerialWeekAlphabet[int(sum[1])%len(appleSerialWeekAlphabet)]
	u0 := appleSerialBase34[int(sum[2])%len(appleSerialBase34)]
	u1 := appleSerialBase34[int(sum[3])%len(appleSerialBase34)]
	u2 := appleSerialBase34[int(sum[4])%len(appleSerialBase34)]
	eeee := macBookPro162EEEECodes[int(sum[5])%len(macBookPro162EEEECodes)]

	var buf [12]byte
	buf[0], buf[1], buf[2] = 'C', '0', '2'
	buf[3] = halfYear
	buf[4] = week
	buf[5], buf[6], buf[7] = u0, u1, u2
	copy(buf[8:12], eeee)
	return string(buf[:])
}

func maskSerialForLog(s string) string {
	if len(s) < 6 {
		return fmt.Sprintf("len=%d", len(s))
	}
	return fmt.Sprintf("%s***(len=%d)", s[:3], len(s))
}

func (s *anisetteService) macSerialPath() string {
	return filepath.Join(s.homeDir, "macos-serial.txt")
}

func (s *anisetteService) loadOrCreateMacSerialLocked(seed []byte) string {
	p := s.macSerialPath()
	if raw, err := os.ReadFile(p); err == nil {
		cand := strings.ToUpper(strings.TrimSpace(string(raw)))
		if isValidAppleSerial(cand) {
			return cand
		}
	}
	srl := deriveMacBookPro162Serial(seed)
	if err := os.WriteFile(p, []byte(srl+"\n"), 0600); err != nil {
		log.Printf("anisette: warn persist macos-serial failed: %v", err)
	}
	return srl
}

func (s *anisetteService) effectiveSerialLocked() string {
	if isValidAppleSerial(s.dev.SerialNumber) {
		return s.dev.SerialNumber
	}
	seed := s.macID[:]
	if s.backend == "android" {
		seed = []byte(s.dev.Identifier)
	}
	srl := deriveMacBookPro162Serial(seed)
	s.dev.SerialNumber = srl
	return srl
}

func (s *anisetteService) loadOrCreateAndroidDevice() error {
	devPath := filepath.Join(s.homeDir, "device.json")
	if raw, err := os.ReadFile(devPath); err == nil {
		var d anisetteDevice
		if json.Unmarshal(raw, &d) == nil && d.UUID != "" && d.Identifier != "" && d.LocalUUID != "" {
			d.ClientInfo = androidClientInfo
			d.UserAgent = androidUserAgent
			if d.RoutingInfo == 0 {
				d.RoutingInfo = 17106176
			}
			dirty := false
			if !isValidAppleSerial(d.SerialNumber) {
				d.SerialNumber = deriveMacBookPro162Serial([]byte(d.Identifier))
				dirty = true
			}
			s.dev = d
			if dirty {
				_ = s.saveAndroidDevice()
			}
			return nil
		}
	}
	id := randomHex(8, false)
	s.dev = anisetteDevice{
		UUID:         randomUUIDv4Upper(),
		ClientInfo:   androidClientInfo,
		UserAgent:    androidUserAgent,
		Identifier:   id,
		LocalUUID:    randomHex(32, true),
		SerialNumber: deriveMacBookPro162Serial([]byte(id)),
		RoutingInfo:  17106176,
	}
	return s.saveAndroidDevice()
}

func (s *anisetteService) saveAndroidDevice() error {
	devPath := filepath.Join(s.homeDir, "device.json")
	raw, err := json.MarshalIndent(s.dev, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(devPath, raw, 0644)
}

func (s *anisetteService) ensureAndroidLibraries() (string, error) {
	libDir := filepath.Join(s.homeDir, "lib", "x86_64")
	if err := os.MkdirAll(libDir, 0755); err != nil {
		return "", err
	}
	corePath := filepath.Join(libDir, "libCoreADI.so")
	sscPath := filepath.Join(libDir, "libstoreservicescore.so")
	if _, err1 := os.Stat(corePath); err1 == nil {
		if _, err2 := os.Stat(sscPath); err2 == nil {
			return libDir, nil
		}
	}

	log.Printf("anisette: downloading Apple Music APK from %s ...", appleMusicAPKURL)
	client := &http.Client{Timeout: 120 * time.Second}
	resp, err := client.Get(appleMusicAPKURL)
	if err != nil {
		return "", fmt.Errorf("download Apple Music APK: %w", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("download Apple Music APK: HTTP %d", resp.StatusCode)
	}
	tmpFile, err := os.CreateTemp(s.homeDir, "applemusic-*.apk")
	if err != nil {
		return "", err
	}
	tmpName := tmpFile.Name()
	defer os.Remove(tmpName)
	if _, err := io.Copy(tmpFile, resp.Body); err != nil {
		tmpFile.Close()
		return "", err
	}
	if err := tmpFile.Close(); err != nil {
		return "", err
	}

	zr, err := zip.OpenReader(tmpName)
	if err != nil {
		return "", fmt.Errorf("open APK zip: %w", err)
	}
	defer zr.Close()

	want := map[string]string{
		"lib/x86_64/libCoreADI.so":           corePath,
		"lib/x86_64/libstoreservicescore.so": sscPath,
	}
	got := 0
	for _, zf := range zr.File {
		dst, ok := want[zf.Name]
		if !ok {
			continue
		}
		rc, err := zf.Open()
		if err != nil {
			return "", err
		}
		data, err := io.ReadAll(rc)
		rc.Close()
		if err != nil {
			return "", err
		}
		if err := os.WriteFile(dst, data, 0644); err != nil {
			return "", err
		}
		got++
	}
	if got != len(want) {
		return "", fmt.Errorf("APK missing expected x86_64 libs (got %d/%d)", got, len(want))
	}
	return libDir, nil
}

func (s *anisetteService) gsaClient() *http.Client {
	if s.client != nil {
		return s.client
	}
	jar, _ := cookiejar.New(nil)
	s.client = &http.Client{
		Timeout: 30 * time.Second,
		Jar:     jar,
		Transport: &http.Transport{
			Proxy:        http.ProxyFromEnvironment,
			TLSNextProto: make(map[string]func(authority string, c *tls.Conn) http.RoundTripper),
			TLSClientConfig: &tls.Config{
				InsecureSkipVerify: true,
			},
		},
	}
	return s.client
}

func (s *anisetteService) addGSAHeaders(req *http.Request) {
	ua := s.dev.UserAgent
	if ua == "" {
		ua = macosUserAgent
	}
	req.Header["User-Agent"] = []string{ua}
	req.Header["Content-Type"] = []string{"application/x-www-form-urlencoded"}
	req.Header["Connection"] = []string{"keep-alive"}
	req.Header["X-Mme-Device-Id"] = []string{s.dev.UUID}
	req.Header["X-MMe-Client-Info"] = []string{s.dev.ClientInfo}
	req.Header["X-Apple-I-MD-LU"] = []string{s.dev.LocalUUID}
	req.Header["X-Apple-I-SRL-NO"] = []string{s.effectiveSerialLocked()}
	req.Header["X-Apple-Client-App-Name"] = []string{"Setup"}
	req.Header["X-Apple-I-Client-Time"] = []string{time.Now().UTC().Format("2006-01-02T15:04:05Z")}
}

// Minimal XML plist dict extractor (supports nested dicts with <key>/<string>/<integer> entries).
func parsePlistNestedStrings(data []byte, section string) (map[string]string, error) {
	dec := xml.NewDecoder(bytes.NewReader(data))
	out := make(map[string]string)

	type frame struct {
		pendingKey string
		name       string
	}
	var stack []frame

	for {
		tok, err := dec.Token()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			return nil, fmt.Errorf("parse plist XML: %w", err)
		}
		switch t := tok.(type) {
		case xml.StartElement:
			switch t.Name.Local {
			case "dict":
				name := ""
				if len(stack) > 0 {
					name = stack[len(stack)-1].pendingKey
					stack[len(stack)-1].pendingKey = ""
				}
				stack = append(stack, frame{name: name})
			case "key":
				var k string
				if err := dec.DecodeElement(&k, &t); err != nil {
					return nil, err
				}
				if len(stack) > 0 {
					stack[len(stack)-1].pendingKey = k
				}
			case "string", "integer":
				var v string
				if err := dec.DecodeElement(&v, &t); err != nil {
					return nil, err
				}
				if len(stack) > 0 {
					cur := &stack[len(stack)-1]
					k := cur.pendingKey
					cur.pendingKey = ""
					if k != "" && (section == "" || cur.name == section) {
						out[k] = v
					}
				}
			default:
				if len(stack) > 0 && t.Name.Local != "plist" {
					stack[len(stack)-1].pendingKey = ""
				}
			}
		case xml.EndElement:
			if t.Name.Local == "dict" && len(stack) > 0 {
				stack = stack[:len(stack)-1]
			}
		}
	}
	return out, nil
}

func (s *anisetteService) loadURLBag() error {
	req, err := http.NewRequest(http.MethodGet, "https://gsa.apple.com/grandslam/GsService2/lookup", nil)
	if err != nil {
		return err
	}
	s.addGSAHeaders(req)
	resp, err := s.gsaClient().Do(req)
	if err != nil {
		return fmt.Errorf("GSA lookup: %w", err)
	}
	defer resp.Body.Close()
	body, err := io.ReadAll(resp.Body)
	if err != nil {
		return err
	}
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("GSA lookup HTTP %d", resp.StatusCode)
	}
	urls, err := parsePlistNestedStrings(body, "urls")
	if err != nil {
		return err
	}
	if urls["midStartProvisioning"] == "" || urls["midFinishProvisioning"] == "" {
		return fmt.Errorf("GSA URL bag missing midStartProvisioning/midFinishProvisioning")
	}
	s.urlBag = urls
	return nil
}

func (s *anisetteService) gsaExchangeStart() ([]byte, error) {
	if len(s.urlBag) == 0 {
		if err := s.loadURLBag(); err != nil {
			return nil, err
		}
	}
	const startBody = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n" +
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n" +
		"<plist version=\"1.0\">\n<dict>\n\t<key>Header</key>\n\t<dict/>\n\t<key>Request</key>\n\t<dict/>\n</dict>\n</plist>"

	req, err := http.NewRequest(http.MethodPost, s.urlBag["midStartProvisioning"], strings.NewReader(startBody))
	if err != nil {
		return nil, err
	}
	s.addGSAHeaders(req)
	resp, err := s.gsaClient().Do(req)
	if err != nil {
		return nil, fmt.Errorf("GSA midStartProvisioning: %w", err)
	}
	body, err := io.ReadAll(resp.Body)
	resp.Body.Close()
	if err != nil {
		return nil, err
	}
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("GSA midStartProvisioning HTTP %d body=%q", resp.StatusCode, string(body))
	}
	res, err := parsePlistNestedStrings(body, "Response")
	if err != nil {
		return nil, err
	}
	spimB64 := res["spim"]
	if spimB64 == "" {
		return nil, fmt.Errorf("startProvisioning missing spim")
	}
	return base64.StdEncoding.DecodeString(strings.TrimSpace(spimB64))
}

func (s *anisetteService) gsaExchangeFinish(cpim []byte) (ptm []byte, tk []byte, rinfo uint64, err error) {
	finishBody := fmt.Sprintf("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"+
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"+
		"<plist version=\"1.0\">\n<dict>\n\t<key>Header</key>\n\t<dict/>\n\t<key>Request</key>\n\t<dict>\n"+
		"\t\t<key>cpim</key>\n\t\t<string>%s</string>\n\t</dict>\n</dict>\n</plist>",
		base64.StdEncoding.EncodeToString(cpim))

	req, err := http.NewRequest(http.MethodPost, s.urlBag["midFinishProvisioning"], strings.NewReader(finishBody))
	if err != nil {
		return nil, nil, 0, err
	}
	s.addGSAHeaders(req)
	resp, err := s.gsaClient().Do(req)
	if err != nil {
		return nil, nil, 0, fmt.Errorf("GSA midFinishProvisioning: %w", err)
	}
	body, err := io.ReadAll(resp.Body)
	resp.Body.Close()
	if err != nil {
		return nil, nil, 0, err
	}
	if resp.StatusCode != http.StatusOK {
		return nil, nil, 0, fmt.Errorf("GSA midFinishProvisioning HTTP %d body=%q", resp.StatusCode, string(body))
	}
	res, err := parsePlistNestedStrings(body, "Response")
	if err != nil {
		return nil, nil, 0, err
	}
	ptmB64 := res["ptm"]
	tkB64 := res["tk"]
	if ptmB64 == "" || tkB64 == "" {
		return nil, nil, 0, fmt.Errorf("finishProvisioning missing ptm/tk")
	}
	ptm, err = base64.StdEncoding.DecodeString(strings.TrimSpace(ptmB64))
	if err != nil {
		return nil, nil, 0, err
	}
	tk, err = base64.StdEncoding.DecodeString(strings.TrimSpace(tkB64))
	if err != nil {
		return nil, nil, 0, err
	}
	rinfo = parseRoutingUint(res["X-Apple-I-MD-RINFO"])
	return ptm, tk, rinfo, nil
}

func (s *anisetteService) macStatePath() string {
	return filepath.Join(s.homeDir, "macos-adi-state.json")
}

func (s *anisetteService) macAMDGuidPath() string {
	return filepath.Join(s.homeDir, "amd-guid")
}

func resolveAMDGUID(hwID []byte) string {
	if len(hwID) > 0 {
		return strings.ToUpper(hex.EncodeToString(hwID))
	}
	return amdDefaultGUID
}

func formatAMDFallbackMarker(targetGUID, fallbackGUID string) string {
	return "fallback:" + targetGUID + "->" + fallbackGUID
}

func amdGuidMatchesMarker(storedMarker, targetGUID string) bool {
	m := strings.TrimSpace(storedMarker)
	if m == "" {
		return false
	}
	if m == targetGUID {
		return true
	}
	return targetGUID != amdDefaultGUID && m == formatAMDFallbackMarker(targetGUID, amdDefaultGUID)
}

func formatAMDGUIDForLog(guid string) string {
	if guid == "" {
		return "<empty>"
	}
	if guid == amdDefaultGUID {
		return "default-40hex"
	}
	if len(guid) <= 12 {
		return guid
	}
	return fmt.Sprintf("%s***(len=%d)", guid[:6], len(guid))
}

func (s *anisetteService) readAMDGuidMarkerLocked() string {
	raw, err := os.ReadFile(s.macAMDGuidPath())
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(raw))
}

func (s *anisetteService) writeAMDGuidMarkerLocked(marker string) error {
	return os.WriteFile(s.macAMDGuidPath(), []byte(strings.TrimSpace(marker)+"\n"), 0600)
}

func (s *anisetteService) persistMacStateLocked() error {
	if s.macEmu == nil {
		return nil
	}
	stateBytes, err := s.macEmu.ExportState(s.macID, s.dev.RoutingInfo)
	if err != nil {
		return err
	}
	return os.WriteFile(s.macStatePath(), stateBytes, 0600)
}

func amdHandshakeHTTP(
	client *http.Client,
	verifyURL, finishURL, guid string,
	startFn func(spim []byte) ([]byte, uint32, error),
	cancelFn func(session uint32),
) (uint32, []byte, []byte, error) {
	req1, err := http.NewRequest(http.MethodGet, verifyURL, nil)
	if err != nil {
		return 0, nil, nil, err
	}
	req1.Header.Set("User-Agent", amdUserAgent)
	resp1, err := client.Do(req1)
	if err != nil {
		return 0, nil, nil, fmt.Errorf("amd verify GET: %w", err)
	}
	_, _ = io.Copy(io.Discard, resp1.Body)
	resp1.Body.Close()
	spimB64 := resp1.Header.Get("X-Apple-AMD-Data")
	if spimB64 == "" {
		return 0, nil, nil, fmt.Errorf("amd verify missing X-Apple-AMD-Data (status=%d action=%q)",
			resp1.StatusCode, resp1.Header.Get("X-Apple-AMD-Action"))
	}
	spim, err := base64.StdEncoding.DecodeString(spimB64)
	if err != nil || len(spim) == 0 {
		return 0, nil, nil, fmt.Errorf("decode X-Apple-AMD-Data: %w", err)
	}

	cpim, session, err := startFn(spim)
	if err != nil {
		return 0, nil, nil, fmt.Errorf("amd StartProvisioning(-1): %w", err)
	}
	payload, err := plist.Marshal(map[string]any{
		"clientData": base64.StdEncoding.EncodeToString(cpim),
		"guid":       guid,
	}, plist.XMLFormat)
	if err != nil {
		cancelFn(session)
		return 0, nil, nil, err
	}
	req2, err := http.NewRequest(http.MethodPost, finishURL, bytes.NewReader(payload))
	if err != nil {
		cancelFn(session)
		return 0, nil, nil, err
	}
	req2.Header.Set("User-Agent", amdUserAgent)
	req2.Header.Set("Content-Type", "application/x-apple-plist")
	resp2, err := client.Do(req2)
	if err != nil {
		cancelFn(session)
		return 0, nil, nil, fmt.Errorf("amd finish POST: %w", err)
	}
	b2, _ := io.ReadAll(io.LimitReader(resp2.Body, 1<<20))
	resp2.Body.Close()
	if resp2.StatusCode != http.StatusOK {
		cancelFn(session)
		return 0, nil, nil, fmt.Errorf("amd finish HTTP %d: %.200s", resp2.StatusCode, string(b2))
	}
	var fobj map[string]any
	if _, err := plist.Unmarshal(b2, &fobj); err != nil {
		cancelFn(session)
		return 0, nil, nil, fmt.Errorf("amd finish plist decode: %w", err)
	}
	ptmStr, _ := fobj["settingInfo"].(string)
	tkStr, _ := fobj["transportKey"].(string)
	ptm, err1 := base64.StdEncoding.DecodeString(ptmStr)
	tk, err2 := base64.StdEncoding.DecodeString(tkStr)
	if err1 != nil || err2 != nil || len(ptm) == 0 || len(tk) == 0 {
		cancelFn(session)
		return 0, nil, nil, fmt.Errorf("amd finish missing settingInfo/transportKey (ptm=%d tk=%d)", len(ptm), len(tk))
	}
	return session, ptm, tk, nil
}

func provisionAMDWithFallback(
	targetGUID string,
	attempt func(guid string) (int, int, error),
) (usedGUID, marker string, fallback bool, ptmLen, tkLen int, err error) {
	ptmLen, tkLen, err = attempt(targetGUID)
	if err == nil {
		return targetGUID, targetGUID, false, ptmLen, tkLen, nil
	}
	if targetGUID == amdDefaultGUID {
		return "", "", false, 0, 0, err
	}
	log.Printf("anisette: AMD (dsid=-1) provisioning with guid=%s failed (%v), falling back to default guid...",
		formatAMDGUIDForLog(targetGUID), err)
	ptmLen, tkLen, fbErr := attempt(amdDefaultGUID)
	if fbErr != nil {
		return "", "", true, 0, 0, fmt.Errorf("amd target(%s) failed: %v; fallback failed: %w",
			formatAMDGUIDForLog(targetGUID), err, fbErr)
	}
	return amdDefaultGUID, formatAMDFallbackMarker(targetGUID, amdDefaultGUID), true, ptmLen, tkLen, nil
}

func (s *anisetteService) provisionMacOSAMDWithGUIDLocked(client *http.Client, guid string) (int, int, error) {
	session, ptm, tk, err := amdHandshakeHTTP(
		client,
		amdVerifyURL,
		amdFinishURL,
		guid,
		func(spim []byte) ([]byte, uint32, error) {
			return s.macEmu.StartProvisioning(amdDSID, spim)
		},
		func(session uint32) {
			s.macEmu.CancelProvisioning(session)
		},
	)
	if err != nil {
		return 0, 0, err
	}
	if err := s.macEmu.FinishProvisioning(session, ptm, tk); err != nil {
		s.macEmu.CancelProvisioning(session)
		return 0, 0, fmt.Errorf("amd FinishProvisioning: %w", err)
	}
	return len(ptm), len(tk), nil
}

func (s *anisetteService) ensureMacOSAMDReadyLocked(forceReprovision bool) error {
	if err := s.ensureReadyLocked(false); err != nil {
		return err
	}
	if s.backend != "macos" || s.macEmu == nil {
		return errors.New("macOS CoreADI backend not active for AMD")
	}
	targetGUID := resolveAMDGUID(config.HardwareID)
	storedMarker := s.readAMDGuidMarkerLocked()
	guidMismatch := !amdGuidMatchesMarker(storedMarker, targetGUID)
	if !forceReprovision && !guidMismatch {
		if ok, err := s.macEmu.IsMachineProvisioned(amdDSID); err == nil && ok {
			return nil
		}
	}

	s.amdCache = nil
	s.amdCacheAt = time.Time{}
	s.amdCacheWall = time.Time{}

	if forceReprovision {
		log.Printf("anisette: AMD (dsid=-1) force reprovision requested (target=%s), running MZAuth otp/1.5 handshake...",
			formatAMDGUIDForLog(targetGUID))
	} else if guidMismatch {
		log.Printf("anisette: AMD (dsid=-1) guid mismatch (stored=%s target=%s), refreshing AMD slot only (GSA dsid=-2 untouched)...",
			formatAMDGUIDForLog(storedMarker), formatAMDGUIDForLog(targetGUID))
	} else {
		log.Printf("anisette: AMD (dsid=-1) not provisioned yet (target=%s), running MZAuth otp/1.5 handshake...",
			formatAMDGUIDForLog(targetGUID))
	}
	client := &http.Client{Timeout: 20 * time.Second}
	usedGUID, marker, fallback, ptmLen, tkLen, err := provisionAMDWithFallback(targetGUID, func(guid string) (int, int, error) {
		return s.provisionMacOSAMDWithGUIDLocked(client, guid)
	})
	if err != nil {
		return err
	}
	if err := s.persistMacStateLocked(); err != nil {
		log.Printf("anisette: warn persist after AMD provisioning failed: %v", err)
	} else if err := s.writeAMDGuidMarkerLocked(marker); err != nil {
		log.Printf("anisette: warn persist amd-guid marker failed: %v", err)
	}
	log.Printf("anisette: AMD (dsid=-1) provisioning complete and persisted (guid=%s fallback=%v ptm=%dB tk=%dB)",
		formatAMDGUIDForLog(usedGUID), fallback, ptmLen, tkLen)
	return nil
}

func cloneStringMap(src map[string]string) map[string]string {
	dst := make(map[string]string, len(src))
	for k, v := range src {
		dst[k] = v
	}
	return dst
}

// wallClockJumped reports whether the system wall clock shifted outside normal TTL drift
// (forward > 5s or backward > 1s), stripping monotonic readings via Round(0) so external
// settimeofday/NTP adjustments immediately invalidate stale cached OTPs.
func wallClockJumped(cachedWall, nowWall time.Time) (bool, time.Duration) {
	if cachedWall.IsZero() {
		return true, 0
	}
	delta := nowWall.Round(0).Sub(cachedWall.Round(0))
	if delta < -time.Second || delta > 5*time.Second {
		return true, delta
	}
	return false, delta
}

func (s *anisetteService) invalidateCachesLocked() {
	s.otpCache = nil
	s.otpCacheAt = time.Time{}
	s.otpCacheWall = time.Time{}
	s.amdCache = nil
	s.amdCacheAt = time.Time{}
	s.amdCacheWall = time.Time{}
}

func (s *anisetteService) GetAMDData() (map[string]string, error) {
	return s.GetAMDDataFresh(false)
}

func (s *anisetteService) GetAMDDataFresh(forceFresh bool) (map[string]string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	now := time.Now()
	nowWall := now.UTC().Round(0)
	if !forceFresh && s.amdCache != nil && time.Since(s.amdCacheAt) < anisetteOTPCacheTTL {
		if jumped, delta := wallClockJumped(s.amdCacheWall, nowWall); !jumped {
			return cloneStringMap(s.amdCache), nil
		} else {
			log.Printf("anisette: wall-clock jump detected (delta=%v), invalidating OTP/AMD cache", delta)
			s.invalidateCachesLocked()
		}
	}
	if err := s.ensureMacOSAMDReadyLocked(false); err != nil {
		return nil, err
	}
	mid, otp, err := s.macEmu.RequestOTP(amdDSID)
	if err != nil {
		log.Printf("anisette: AMD RequestOTP(-1) failed (%v), re-provisioning...", err)
		s.amdCache = nil
		s.amdCacheAt = time.Time{}
		s.amdCacheWall = time.Time{}
		if rerr := s.ensureMacOSAMDReadyLocked(true); rerr != nil {
			return nil, rerr
		}
		mid, otp, err = s.macEmu.RequestOTP(amdDSID)
		if err != nil {
			return nil, err
		}
	}
	res := map[string]string{
		"X-Apple-AMD":          base64.StdEncoding.EncodeToString(otp),
		"X-Apple-AMD-M":        base64.StdEncoding.EncodeToString(mid),
		"X-Hakios-ADI-Backend": "macos-amd",
	}
	stamp := time.Now()
	s.amdCache = cloneStringMap(res)
	s.amdCacheAt = stamp
	s.amdCacheWall = stamp.UTC().Round(0)
	return res, nil
}

func (s *anisetteService) GetOTPForDSID(dsId uint64) (midB64, otpB64 string, provisioned bool, err error) {
	if dsId == amdDSID {
		d, err := s.GetAMDData()
		if err != nil {
			return "", "", false, err
		}
		return d["X-Apple-AMD-M"], d["X-Apple-AMD"], true, nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.ensureReadyLocked(false); err != nil {
		return "", "", false, err
	}
	if s.backend != "macos" || s.macEmu == nil {
		return "", "", false, errors.New("macOS CoreADI backend required")
	}
	ok, err := s.macEmu.IsMachineProvisioned(dsId)
	if err != nil {
		return "", "", false, err
	}
	if !ok {
		return "", "", false, nil
	}
	mid, otp, err := s.macEmu.RequestOTP(dsId)
	if err != nil {
		return "", "", false, err
	}
	return base64.StdEncoding.EncodeToString(mid), base64.StdEncoding.EncodeToString(otp), true, nil
}

func (s *anisetteService) StartProvisioningForDSID(dsId uint64, spim []byte) ([]byte, uint32, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.ensureReadyLocked(false); err != nil {
		return nil, 0, err
	}
	if s.backend != "macos" || s.macEmu == nil {
		return nil, 0, errors.New("macOS CoreADI backend required")
	}
	return s.macEmu.StartProvisioning(dsId, spim)
}

func (s *anisetteService) FinishProvisioningForSession(session uint32, ptm, tk []byte) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.macEmu == nil {
		return errors.New("macOS CoreADI not initialized")
	}
	if err := s.macEmu.FinishProvisioning(session, ptm, tk); err != nil {
		return err
	}
	if err := s.persistMacStateLocked(); err != nil {
		log.Printf("anisette: warn persist after FinishProvisioning failed: %v", err)
	}
	return nil
}

func (s *anisetteService) ensureMacOSReadyLocked(binPath string, forceReprovision bool) error {
	s.backend = "macos"
	statePath := s.macStatePath()

	if forceReprovision {
		if s.macEmu != nil {
			_ = s.macEmu.Close()
			s.macEmu = nil
		}
		_ = os.Remove(statePath)
		_ = os.Remove(s.macSerialPath())
		_ = os.Remove(s.macAMDGuidPath())
	}

	if s.macEmu == nil {
		var hostPtr *[16]byte
		var files map[string][]byte
		if st, idB, hostB, fMap, err := loadMacADIState(statePath); err == nil {
			s.macID = idB
			hostCopy := hostB
			hostPtr = &hostCopy
			files = fMap
			srl := s.loadOrCreateMacSerialLocked(idB[:])
			s.dev = anisetteDevice{
				UUID:         formatUUIDUpper(idB),
				ClientInfo:   macosClientInfo,
				UserAgent:    macosUserAgent,
				Identifier:   st.Identifier,
				LocalUUID:    sha256UpperHex(idB[:]),
				SerialNumber: srl,
				RoutingInfo:  st.RoutingInfo,
			}
			log.Printf("anisette: restoring persisted macOS ADI state (%d files, uuid=%s, srl=%s)",
				len(files), s.dev.UUID, maskSerialForLog(srl))
		} else {
			_, _ = rand.Read(s.macID[:])
			srl := s.loadOrCreateMacSerialLocked(s.macID[:])
			s.dev = anisetteDevice{
				UUID:         formatUUIDUpper(s.macID),
				ClientInfo:   macosClientInfo,
				UserAgent:    macosUserAgent,
				Identifier:   hex.EncodeToString(s.macID[:]),
				LocalUUID:    sha256UpperHex(s.macID[:]),
				SerialNumber: srl,
			}
			log.Printf("anisette: initialized fresh macOS identity (uuid=%s, srl=%s)",
				s.dev.UUID, maskSerialForLog(srl))
		}
		emu, err := NewMacOSADIEmu(context.Background(), binPath, hostPtr, files)
		if err != nil {
			return err
		}
		s.macEmu = emu
	}

	provisioned, err := s.macEmu.IsMachineProvisioned(anisetteDSID)
	if err != nil {
		return err
	}
	if !provisioned {
		log.Printf("anisette: macOS CoreADI not provisioned yet, starting GSA handshake...")
		spim, err := s.gsaExchangeStart()
		if err != nil {
			return err
		}
		cpim, session, err := s.macEmu.StartProvisioning(anisetteDSID, spim)
		if err != nil {
			return err
		}
		log.Printf("anisette: macOS StartProvisioning ok (spim=%dB -> cpim=%dB session=%#x)", len(spim), len(cpim), session)
		ptm, tk, rinfo, err := s.gsaExchangeFinish(cpim)
		if err != nil {
			s.macEmu.CancelProvisioning(session)
			return err
		}
		if err := s.macEmu.FinishProvisioning(session, ptm, tk); err != nil {
			s.macEmu.CancelProvisioning(session)
			return err
		}
		if rinfo == 0 {
			rinfo = 17106176
		}
		if err := s.macEmu.SetRouting(anisetteDSID, rinfo); err != nil {
			return err
		}
		s.dev.RoutingInfo = rinfo
		stateBytes, err := s.macEmu.ExportState(s.macID, rinfo)
		if err != nil {
			return err
		}
		if err := os.WriteFile(statePath, stateBytes, 0600); err != nil {
			return err
		}
		log.Printf("anisette: macOS GSA provisioning complete (routingInfo=%d, state persisted to %s)", rinfo, statePath)
	} else if s.dev.RoutingInfo == 0 {
		if r, err := s.macEmu.GetRouting(anisetteDSID); err == nil && r != 0 {
			s.dev.RoutingInfo = r
		}
	}

	s.ready = true
	s.lastErr = ""
	return nil
}

func (s *anisetteService) ensureAndroidReadyLocked(forceReprovision bool) error {
	s.backend = "android"
	if s.dev.UUID == "" {
		if err := s.loadOrCreateAndroidDevice(); err != nil {
			return err
		}
	}
	if s.andEmu == nil {
		libDir, err := s.ensureAndroidLibraries()
		if err != nil {
			return err
		}
		emu, err := NewADIEmu(context.Background(), libDir)
		if err != nil {
			return err
		}
		if err := emu.SetProvisioningPath(s.homeDir); err != nil {
			_ = emu.Close()
			return err
		}
		if err := emu.SetAndroidID(s.dev.Identifier); err != nil {
			_ = emu.Close()
			return err
		}
		s.andEmu = emu
	}
	if forceReprovision {
		_ = s.andEmu.EraseProvisioning(anisetteDSID)
	}
	provisioned, err := s.andEmu.IsMachineProvisioned(anisetteDSID)
	if err != nil {
		return err
	}
	if !provisioned {
		log.Printf("anisette: Android CoreADI not provisioned yet, starting GSA handshake...")
		spim, err := s.gsaExchangeStart()
		if err != nil {
			return err
		}
		cpim, session, err := s.andEmu.StartProvisioning(anisetteDSID, spim)
		if err != nil {
			return err
		}
		ptm, tk, rinfo, err := s.gsaExchangeFinish(cpim)
		if err != nil {
			s.andEmu.DestroyProvisioning(session)
			return err
		}
		if rinfo != 0 {
			s.dev.RoutingInfo = rinfo
			_ = s.saveAndroidDevice()
		}
		if err := s.andEmu.EndProvisioning(session, ptm, tk); err != nil {
			s.andEmu.DestroyProvisioning(session)
			return err
		}
		log.Printf("anisette: Android GSA provisioning complete (routingInfo=%d)", s.dev.RoutingInfo)
	}
	s.ready = true
	s.lastErr = ""
	return nil
}

func (s *anisetteService) ensureReadyLocked(forceReprovision bool) error {
	if err := os.MkdirAll(s.homeDir, 0755); err != nil {
		return err
	}
	macBin := filepath.Join(s.homeDir, "CoreADI-26.x86_64")
	if os.Getenv("ANISETTE_BACKEND") != "android" {
		if _, err := os.Stat(macBin); err == nil {
			return s.ensureMacOSReadyLocked(macBin, forceReprovision)
		}
	}
	return s.ensureAndroidReadyLocked(forceReprovision)
}

func (s *anisetteService) Warmup() {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.ensureReadyLocked(false); err != nil {
		s.lastErr = err.Error()
		log.Printf("anisette: initial warmup warning (will retry on first request): %v", err)
		return
	}
	log.Printf("anisette: CoreADI ready (backend=%s uuid=%s rinfo=%d)", s.backend, s.dev.UUID, s.dev.RoutingInfo)
	if s.backend == "macos" && s.macEmu != nil {
		if err := s.ensureMacOSAMDReadyLocked(false); err != nil {
			log.Printf("anisette: initial AMD warmup warning (will retry on /amd): %v", err)
		}
	}
}

func (s *anisetteService) requestOTPLocked() ([]byte, []byte, uint64, error) {
	if s.backend == "macos" && s.macEmu != nil {
		mid, otp, err := s.macEmu.RequestOTP(anisetteDSID)
		if err != nil {
			return nil, nil, 0, err
		}
		rinfo := s.dev.RoutingInfo
		if r, err := s.macEmu.GetRouting(anisetteDSID); err == nil && r != 0 {
			rinfo = r
		}
		return mid, otp, rinfo, nil
	}
	mid, otp, err := s.andEmu.RequestOTP(anisetteDSID)
	if err != nil {
		return nil, nil, 0, err
	}
	return mid, otp, s.dev.RoutingInfo, nil
}

func (s *anisetteService) GetData() (map[string]string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	now := time.Now()
	nowWall := now.UTC().Round(0)
	if s.otpCache != nil && time.Since(s.otpCacheAt) < anisetteOTPCacheTTL {
		if jumped, delta := wallClockJumped(s.otpCacheWall, nowWall); !jumped {
			res := cloneStringMap(s.otpCache)
			res["X-Apple-I-Client-Time"] = nowWall.Format("2006-01-02T15:04:05Z")
			return res, nil
		} else {
			log.Printf("anisette: wall-clock jump detected (delta=%v), invalidating OTP/AMD cache", delta)
			s.invalidateCachesLocked()
		}
	}
	if err := s.ensureReadyLocked(false); err != nil {
		s.lastErr = err.Error()
		return nil, err
	}
	mid, otp, rinfo, err := s.requestOTPLocked()
	if err != nil {
		log.Printf("anisette: RequestOTP failed (%v), attempting reprovision", err)
		s.otpCache = nil
		s.otpCacheAt = time.Time{}
		s.otpCacheWall = time.Time{}
		if rerr := s.ensureReadyLocked(true); rerr != nil {
			s.lastErr = rerr.Error()
			return nil, rerr
		}
		mid, otp, rinfo, err = s.requestOTPLocked()
		if err != nil {
			s.lastErr = err.Error()
			return nil, err
		}
	}
	if rinfo == 0 {
		rinfo = 17106176
	}
	stamp := time.Now()
	stampWall := stamp.UTC().Round(0)
	res := map[string]string{
		"X-Apple-I-Client-Time": stampWall.Format("2006-01-02T15:04:05Z"),
		"X-Apple-I-MD":          base64.StdEncoding.EncodeToString(otp),
		"X-Apple-I-MD-M":        base64.StdEncoding.EncodeToString(mid),
		"X-Apple-I-MD-RINFO":    strconv.FormatUint(rinfo, 10),
		"X-Apple-I-MD-LU":       s.dev.LocalUUID,
		"X-Apple-I-SRL-NO":      s.effectiveSerialLocked(),
		"X-MMe-Client-Info":     s.dev.ClientInfo,
		"X-Apple-I-TimeZone":    "UTC",
		"X-Apple-Locale":        "en_US",
		"X-Mme-Device-Id":       s.dev.UUID,
		"X-Hakios-ADI-Backend":  s.backend,
	}
	s.otpCache = cloneStringMap(res)
	s.otpCacheAt = stamp
	s.otpCacheWall = stampWall
	return res, nil
}

func (s *anisetteService) Reprovision() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.invalidateCachesLocked()
	if err := s.ensureReadyLocked(true); err != nil {
		s.lastErr = err.Error()
		return err
	}
	return nil
}

func (s *anisetteService) Health() string {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ready {
		return "ready:" + s.backend
	}
	if s.lastErr != "" {
		return "error: " + s.lastErr
	}
	return "initializing"
}

func startAnisetteServer() {
	if os.Getenv("ANISETTE_DISABLE") == "1" {
		return
	}
	addr := os.Getenv("ANISETTE_ADDR")
	if addr == "" {
		addr = anisetteDefaultAddr
	}
	svc := newAnisetteService()
	go svc.Warmup()

	mux := http.NewServeMux()
	mux.HandleFunc("/health", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/plain")
		_, _ = io.WriteString(w, svc.Health()+"\n")
	})
	mux.HandleFunc("/reprovision", func(w http.ResponseWriter, r *http.Request) {
		if err := svc.Reprovision(); err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		w.Header().Set("Content-Type", "text/plain")
		_, _ = io.WriteString(w, "ok\n")
	})
	mux.HandleFunc("/amd", func(w http.ResponseWriter, r *http.Request) {
		fresh := r.URL.Query().Get("fresh") == "1"
		data, err := svc.GetAMDDataFresh(fresh)
		if err != nil {
			log.Printf("anisette: GET /amd (fresh=%v) failed: %v", fresh, err)
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		enc := json.NewEncoder(w)
		enc.SetEscapeHTML(false)
		_ = enc.Encode(data)
		log.Printf("anisette[macos-amd]: served AMD OTP (fresh=%v mid=%dB otp=%dB)", fresh, len(data["X-Apple-AMD-M"]), len(data["X-Apple-AMD"]))
	})
	mux.HandleFunc("/amd/reprovision", func(w http.ResponseWriter, r *http.Request) {
		svc.mu.Lock()
		svc.amdCache = nil
		svc.amdCacheAt = time.Time{}
		svc.amdCacheWall = time.Time{}
		err := svc.ensureMacOSAMDReadyLocked(true)
		svc.mu.Unlock()
		if err != nil {
			log.Printf("anisette[macos-amd]: /amd/reprovision failed: %v", err)
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		log.Printf("anisette[macos-amd]: /amd/reprovision completed")
		w.Header().Set("Content-Type", "text/plain")
		_, _ = io.WriteString(w, "ok\n")
	})
	mux.HandleFunc("/adi/otp", func(w http.ResponseWriter, r *http.Request) {
		dsStr := r.URL.Query().Get("dsid")
		dsId, err := strconv.ParseUint(dsStr, 10, 64)
		if err != nil {
			http.Error(w, "invalid dsid", http.StatusBadRequest)
			return
		}
		midB64, otpB64, ok, err := svc.GetOTPForDSID(dsId)
		if err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		if !ok {
			http.Error(w, "not provisioned", http.StatusNotFound)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]string{
			"mid": midB64,
			"otp": otpB64,
		})
	})
	mux.HandleFunc("/adi/provision/start", func(w http.ResponseWriter, r *http.Request) {
		dsStr := r.URL.Query().Get("dsid")
		dsId, err := strconv.ParseUint(dsStr, 10, 64)
		if err != nil {
			http.Error(w, "invalid dsid", http.StatusBadRequest)
			return
		}
		spim, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
		if err != nil || len(spim) == 0 {
			http.Error(w, "empty spim", http.StatusBadRequest)
			return
		}
		cpim, session, err := svc.StartProvisioningForDSID(dsId, spim)
		if err != nil {
			log.Printf("anisette: /adi/provision/start dsid=%d err=%v", dsId, err)
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		log.Printf("anisette: /adi/provision/start dsid=%d ok cpim=%dB session=%d", dsId, len(cpim), session)
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]any{
			"session": session,
			"cpim":    base64.StdEncoding.EncodeToString(cpim),
		})
	})
	mux.HandleFunc("/adi/provision/end", func(w http.ResponseWriter, r *http.Request) {
		sessStr := r.URL.Query().Get("session")
		sess64, err := strconv.ParseUint(sessStr, 10, 32)
		if err != nil {
			http.Error(w, "invalid session", http.StatusBadRequest)
			return
		}
		var reqObj struct {
			PTM string `json:"ptm"`
			TK  string `json:"tk"`
		}
		if err := json.NewDecoder(io.LimitReader(r.Body, 1<<20)).Decode(&reqObj); err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		ptm, err1 := base64.StdEncoding.DecodeString(reqObj.PTM)
		tk, err2 := base64.StdEncoding.DecodeString(reqObj.TK)
		if err1 != nil || err2 != nil || len(ptm) == 0 || len(tk) == 0 {
			http.Error(w, "invalid ptm/tk", http.StatusBadRequest)
			return
		}
		if err := svc.FinishProvisioningForSession(uint32(sess64), ptm, tk); err != nil {
			log.Printf("anisette: /adi/provision/end session=%d err=%v", sess64, err)
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		log.Printf("anisette: /adi/provision/end session=%d ok (persisted)", sess64)
		w.Header().Set("Content-Type", "application/json")
		_, _ = io.WriteString(w, "{\"ok\":true}\n")
	})
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/" {
			http.NotFound(w, r)
			return
		}
		if r.Method != http.MethodGet {
			http.Error(w, "GET only", http.StatusMethodNotAllowed)
			return
		}
		data, err := svc.GetData()
		if err != nil {
			log.Printf("anisette: GET / failed: %v", err)
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		w.Header().Set("Implementation-Version", "hakios-anisette-unicorn-macos 2.0")
		enc := json.NewEncoder(w)
		enc.SetEscapeHTML(false)
		_ = enc.Encode(data)
		log.Printf("anisette[%s]: served OTP (mid=%dB otp=%dB rinfo=%s)",
			data["X-Hakios-ADI-Backend"], len(data["X-Apple-I-MD-M"]), len(data["X-Apple-I-MD"]), data["X-Apple-I-MD-RINFO"])
	})

	log.Printf("anisette: listening on %s (home=%s)", addr, svc.homeDir)
	go func() {
		if err := http.ListenAndServe(addr, mux); err != nil {
			log.Printf("anisette: server exited: %v", err)
		}
	}()
}
