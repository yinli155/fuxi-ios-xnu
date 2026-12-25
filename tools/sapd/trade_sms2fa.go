package main

import (
	"bytes"
	"context"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"net/http/cookiejar"
	"net/url"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode"

	"howett.net/plist"
)

const (
	tradeAppleWidgetKey   = "d39ba9916b7251055b22c7f910e2ea796ee65e98b2ddecea8f5dde8d9d1a815d"
	tradeAppleWebUA       = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.6 Safari/605.1.15"
	tradeConfiguratorUA   = "Configurator/2.17 (Macintosh; OS X 15.2; 24C5089c) AppleWebKit/0620.1.16.11.6"
	tradeDefaultGUID      = "D011E5EBA78F"
	tradeMaxReqBytes      = 16 << 10
	tradeMaxAuthRedirects = 4
	tradeRFC5054N2048Hex  = "AC6BDB41324A9A9BF166DE5E1389582FAF72B6651987EE07FC319294" +
		"3DB56050A37329CBB4A099ED8193E0757767A13DD52312AB4B03310D" +
		"CD7F48A9DA04FD50E8083969EDB767B0CF6095179A163AB3661A05FB" +
		"D5FAAAE82918A9962F0B93B855F97993EC975EEAA80D740ADBF4FF74" +
		"7359D041D5C33EA71D281E446B14773BCA97B43A23FB801676BD207A" +
		"436C6481F1D2B9078717461A5B9D32E688F87748544523B524B0D57D" +
		"5EA77A2775D2ECFA032CFBDBF52FB3786160279004E57AE6AF874E73" +
		"03CE53299CCC041C7BC308D82A5698F3A8D0C38271AE35F8E9DBFBB6" +
		"94B5C803D89F7AE435DE236D525F54759B65E372FCD68EF20FA7111F" +
		"9E4AFF73"
)

var (
	tradePlistXMLRe = regexp.MustCompile(`(?is)<plist\b[^>]*>.*?</plist>`)
	tradePodHostRe  = regexp.MustCompile(`(?i)^p(\d+)-buy\.itunes\.apple\.com$`)
)

type tradeCookie struct {
	Name        string `json:"name"`
	Value       string `json:"value"`
	Domain      string `json:"domain"`
	Path        string `json:"path"`
	Secure      bool   `json:"secure"`
	HttpOnly    bool   `json:"http_only"`
	ExpiresUnix int64  `json:"expires_unix"`
}

type tradeSMSSendReq struct {
	Email    string `json:"email"`
	Password string `json:"password"`
	PhoneID  int    `json:"phone_id,omitempty"`
}

type tradeSMSSendResp struct {
	OK             bool   `json:"ok"`
	SMSSent        bool   `json:"sms_sent"`
	PopupTriggered bool   `json:"popup_triggered"`
	BadPassword    bool   `json:"bad_password,omitempty"`
	PhoneMask      string `json:"phone_mask,omitempty"`
	Error          string `json:"error,omitempty"`
}

type tradeSMSExchangeReq struct {
	Email    string `json:"email"`
	Password string `json:"password"`
	Code     string `json:"code"`
	Pod      string `json:"pod,omitempty"`
	GUID     string `json:"guid,omitempty"`
}

type tradeSMSExchangeResp struct {
	OK            bool          `json:"ok"`
	BadPassword   bool          `json:"bad_password,omitempty"`
	FailureType   string        `json:"failure_type,omitempty"`
	Error         string        `json:"error,omitempty"`
	PasswordToken string        `json:"password_token,omitempty"`
	DSID          string        `json:"dsid,omitempty"`
	StoreFront    string        `json:"storefront,omitempty"`
	Pod           string        `json:"pod,omitempty"`
	Cookies       []tradeCookie `json:"cookies,omitempty"`
}

func tradeIsShieldCookie(name string) bool {
	return strings.HasPrefix(strings.ToLower(strings.TrimSpace(name)), "cmrc_shld")
}

type tradeCleanJar struct {
	inner *cookiejar.Jar
	mu    sync.Mutex
	all   map[string]tradeCookie
}

func newTradeCleanJar() (*tradeCleanJar, error) {
	j, err := cookiejar.New(nil)
	if err != nil {
		return nil, err
	}
	return &tradeCleanJar{inner: j, all: make(map[string]tradeCookie)}, nil
}

func (c *tradeCleanJar) SetCookies(u *url.URL, cookies []*http.Cookie) {
	filtered := make([]*http.Cookie, 0, len(cookies))
	c.mu.Lock()
	for _, ck := range cookies {
		if ck == nil || tradeIsShieldCookie(ck.Name) {
			continue
		}
		filtered = append(filtered, ck)
		dom := strings.ToLower(strings.TrimSpace(ck.Domain))
		if dom == "" && u != nil {
			dom = strings.ToLower(u.Hostname())
		}
		if dom != "apple.com" && !strings.HasSuffix(dom, ".apple.com") {
			continue
		}
		p := ck.Path
		if p == "" {
			p = "/"
		}
		var exp int64
		if !ck.Expires.IsZero() && ck.Expires.Unix() > 1700000000 {
			exp = ck.Expires.Unix()
		}
		key := ck.Name + "|" + dom + "|" + p
		c.all[key] = tradeCookie{
			Name:        ck.Name,
			Value:       ck.Value,
			Domain:      dom,
			Path:        p,
			Secure:      ck.Secure,
			HttpOnly:    ck.HttpOnly,
			ExpiresUnix: exp,
		}
	}
	c.mu.Unlock()
	if len(filtered) > 0 {
		c.inner.SetCookies(u, filtered)
	}
}

func (c *tradeCleanJar) Cookies(u *url.URL) []*http.Cookie {
	raw := c.inner.Cookies(u)
	out := make([]*http.Cookie, 0, len(raw))
	for _, ck := range raw {
		if ck == nil || tradeIsShieldCookie(ck.Name) {
			continue
		}
		out = append(out, ck)
	}
	return out
}

func (c *tradeCleanJar) ExportCookies() ([]tradeCookie, string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	cks := make([]tradeCookie, 0, len(c.all))
	podVal := ""
	for _, ck := range c.all {
		if tradeIsShieldCookie(ck.Name) {
			continue
		}
		if ck.Name == "itspod" && ck.Value != "" {
			podVal = ck.Value
		}
		cks = append(cks, ck)
	}
	sort.Slice(cks, func(i, j int) bool {
		if cks[i].Name != cks[j].Name {
			return cks[i].Name < cks[j].Name
		}
		return cks[i].Domain < cks[j].Domain
	})
	return cks, podVal
}

func tradePBKDF2SHA256(password, salt []byte, iter, keyLen int) []byte {
	hashLen := sha256.Size
	numBlocks := (keyLen + hashLen - 1) / hashLen
	dk := make([]byte, 0, numBlocks*hashLen)
	var blockIdx [4]byte
	mac := hmac.New(sha256.New, password)
	u := make([]byte, 0, hashLen)
	t := make([]byte, hashLen)
	for b := 1; b <= numBlocks; b++ {
		binary.BigEndian.PutUint32(blockIdx[:], uint32(b))
		mac.Reset()
		mac.Write(salt)
		mac.Write(blockIdx[:])
		u = mac.Sum(u[:0])
		copy(t, u)
		for i := 1; i < iter; i++ {
			mac.Reset()
			mac.Write(u)
			u = mac.Sum(u[:0])
			for j := range t {
				t[j] ^= u[j]
			}
		}
		dk = append(dk, t...)
	}
	return dk[:keyLen]
}

func tradePadBigInt(v *big.Int, size int) []byte {
	b := v.Bytes()
	if len(b) >= size {
		return b[len(b)-size:]
	}
	out := make([]byte, size)
	copy(out[size-len(b):], b)
	return out
}

func tradeSHA256Multi(parts ...[]byte) []byte {
	h := sha256.New()
	for _, p := range parts {
		h.Write(p)
	}
	return h.Sum(nil)
}

func tradeSetIDMSAHeaders(req *http.Request, scnt, sessionID string) {
	req.Header.Set("Accept", "application/json")
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("User-Agent", tradeAppleWebUA)
	req.Header.Set("Origin", "https://idmsa.apple.com")
	req.Header.Set("Referer", "https://idmsa.apple.com/")
	req.Header.Set("X-Requested-With", "XMLHttpRequest")
	req.Header.Set("X-Apple-Widget-Key", tradeAppleWidgetKey)
	req.Header.Set("X-Apple-OAuth-Client-Id", tradeAppleWidgetKey)
	req.Header.Set("X-Apple-OAuth-Client-Type", "firstPartyAuth")
	req.Header.Set("X-Apple-OAuth-Redirect-URI", "https://www.icloud.com")
	req.Header.Set("X-Apple-OAuth-Response-Mode", "web_message")
	req.Header.Set("X-Apple-OAuth-Response-Type", "code")
	req.Header.Set("X-Apple-Frame-Id", "auth-2fa-trigger")
	if scnt != "" {
		req.Header.Set("scnt", scnt)
	}
	if sessionID != "" {
		req.Header.Set("X-Apple-ID-Session-Id", sessionID)
	}
}

type tradeIDMSAInitResp struct {
	Iteration int    `json:"iteration"`
	Salt      string `json:"salt"`
	Protocol  string `json:"protocol"`
	B         string `json:"b"`
	C         string `json:"c"`
}

type tradeIDMSAPhone struct {
	ID                 int    `json:"id"`
	NumberWithDialCode string `json:"numberWithDialCode"`
}

type tradeIDMSAAuthResp struct {
	TrustedPhoneNumbers []tradeIDMSAPhone `json:"trustedPhoneNumbers"`
	TrustedPhoneNumber  *tradeIDMSAPhone  `json:"trustedPhoneNumber"`
}

func tradeSendSMS2FA(ctx context.Context, email, password string, preferredPhoneID int) tradeSMSSendResp {
	N, ok := new(big.Int).SetString(tradeRFC5054N2048Hex, 16)
	if !ok {
		return tradeSMSSendResp{Error: "internal bad RFC5054 N"}
	}
	const padLen = 256
	g := big.NewInt(2)
	nBytes := tradePadBigInt(N, padLen)
	gBytes := tradePadBigInt(g, padLen)

	aRand := make([]byte, 32)
	if _, err := rand.Read(aRand); err != nil {
		return tradeSMSSendResp{Error: "rand failed"}
	}
	a := new(big.Int).SetBytes(aRand)
	A := new(big.Int).Exp(g, a, N)
	aPad := tradePadBigInt(A, padLen)

	jar, _ := cookiejar.New(nil)
	client := &http.Client{Timeout: 25 * time.Second, Jar: jar}

	var scnt, sessID string
	var authHTTP int

	initPayload, _ := json.Marshal(map[string]any{
		"a":           base64.StdEncoding.EncodeToString(aPad),
		"accountName": email,
		"protocols":   []string{"s2k", "s2k_fo"},
	})
	reqInit, _ := http.NewRequestWithContext(ctx, http.MethodPost, "https://idmsa.apple.com/appleauth/auth/signin/init", bytes.NewReader(initPayload))
	tradeSetIDMSAHeaders(reqInit, "", "")
	respInit, err := client.Do(reqInit)
	if err != nil {
		log.Printf("trade-sms2fa: idmsa signin/init net err: %v", err)
		return tradeSMSSendResp{Error: "network error on signin/init"}
	}
	initBody, _ := io.ReadAll(io.LimitReader(respInit.Body, 64<<10))
	respInit.Body.Close()
	log.Printf("trade-sms2fa: idmsa signin/init http=%d", respInit.StatusCode)

	if respInit.StatusCode == 200 {
		var ir tradeIDMSAInitResp
		if err := json.Unmarshal(initBody, &ir); err == nil && ir.Salt != "" && ir.B != "" && ir.C != "" {
			saltBytes, e1 := base64.StdEncoding.DecodeString(ir.Salt)
			bBytes, e2 := base64.StdEncoding.DecodeString(ir.B)
			if e1 == nil && e2 == nil && len(saltBytes) > 0 && len(bBytes) > 0 {
				B := new(big.Int).SetBytes(bBytes)
				if new(big.Int).Mod(B, N).Sign() != 0 {
					bPad := tradePadBigInt(B, padLen)
					pwSum := sha256.Sum256([]byte(password))
					var pwInput []byte
					if ir.Protocol == "s2k_fo" {
						pwInput = []byte(hex.EncodeToString(pwSum[:]))
					} else {
						pwInput = pwSum[:]
					}
					derivedKey := tradePBKDF2SHA256(pwInput, saltBytes, ir.Iteration, 32)
					inner := tradeSHA256Multi([]byte(":"), derivedKey)
					x := new(big.Int).SetBytes(tradeSHA256Multi(saltBytes, inner))
					k := new(big.Int).SetBytes(tradeSHA256Multi(nBytes, gBytes))
					u := new(big.Int).SetBytes(tradeSHA256Multi(aPad, bPad))

					gx := new(big.Int).Exp(g, x, N)
					kgx := new(big.Int).Mod(new(big.Int).Mul(k, gx), N)
					base := new(big.Int).Sub(B, kgx)
					base.Mod(base, N)
					if base.Sign() < 0 {
						base.Add(base, N)
					}
					exp := new(big.Int).Add(a, new(big.Int).Mul(u, x))
					S := new(big.Int).Exp(base, exp, N)
					K := tradeSHA256Multi(tradePadBigInt(S, padLen))

					hN := tradeSHA256Multi(nBytes)
					hG := tradeSHA256Multi(gBytes)
					hNxorG := make([]byte, sha256.Size)
					for i := range hNxorG {
						hNxorG[i] = hN[i] ^ hG[i]
					}
					hI := tradeSHA256Multi([]byte(email))
					m1 := tradeSHA256Multi(hNxorG, hI, saltBytes, aPad, bPad, K)
					m2 := tradeSHA256Multi(aPad, m1, K)
					clear(pwSum[:])
					clear(derivedKey)
					clear(K)

					compPayload, _ := json.Marshal(map[string]any{
						"accountName": email,
						"c":           ir.C,
						"m1":          base64.StdEncoding.EncodeToString(m1),
						"m2":          base64.StdEncoding.EncodeToString(m2),
						"rememberMe":  false,
					})
					reqComp, _ := http.NewRequestWithContext(ctx, http.MethodPost,
						"https://idmsa.apple.com/appleauth/auth/signin/complete?isRememberMeEnabled=false",
						bytes.NewReader(compPayload))
					tradeSetIDMSAHeaders(reqComp, respInit.Header.Get("scnt"), respInit.Header.Get("X-Apple-ID-Session-Id"))
					respComp, err := client.Do(reqComp)
					if err == nil {
						_, _ = io.ReadAll(io.LimitReader(respComp.Body, 32<<10))
						respComp.Body.Close()
						scnt = respComp.Header.Get("scnt")
						sessID = respComp.Header.Get("X-Apple-ID-Session-Id")
						authHTTP = respComp.StatusCode
						log.Printf("trade-sms2fa: idmsa signin/complete http=%d proto=%s scnt=%v sid=%v",
							authHTTP, ir.Protocol, scnt != "", sessID != "")
					}
				}
			}
		}
	}

	if scnt == "" || sessID == "" {
		badPw := (authHTTP == 401 || authHTTP == 403)
		return tradeSMSSendResp{
			OK:          false,
			BadPassword: badPw,
			Error:       fmt.Sprintf("idmsa auth http=%d", authHTTP),
		}
	}

	// Best-effort SMS trigger: failure NEVER aborts (trusted-device popup already triggered at HTTP 409).
	out := tradeSMSSendResp{
		OK:             true,
		PopupTriggered: true,
		SMSSent:        false,
	}

	reqAuth, _ := http.NewRequestWithContext(ctx, http.MethodGet, "https://idmsa.apple.com/appleauth/auth", nil)
	tradeSetIDMSAHeaders(reqAuth, scnt, sessID)
	respAuth, err := client.Do(reqAuth)
	if err != nil {
		log.Printf("trade-sms2fa: GET /appleauth/auth err=%v (fallback to trusted-device popup)", err)
		return out
	}
	authBody, _ := io.ReadAll(io.LimitReader(respAuth.Body, 64<<10))
	respAuth.Body.Close()
	if s2 := respAuth.Header.Get("scnt"); s2 != "" {
		scnt = s2
	}
	log.Printf("trade-sms2fa: GET /appleauth/auth http=%d", respAuth.StatusCode)

	var ar tradeIDMSAAuthResp
	_ = json.Unmarshal(authBody, &ar)
	phones := ar.TrustedPhoneNumbers
	if len(phones) == 0 && ar.TrustedPhoneNumber != nil && ar.TrustedPhoneNumber.ID > 0 {
		phones = append(phones, *ar.TrustedPhoneNumber)
	}

	chosenID := preferredPhoneID
	chosenMask := ""
	if len(phones) > 0 {
		if chosenID <= 0 {
			chosenID = phones[0].ID
			chosenMask = phones[0].NumberWithDialCode
		} else {
			for _, p := range phones {
				if p.ID == chosenID {
					chosenMask = p.NumberWithDialCode
					break
				}
			}
			if chosenMask == "" {
				chosenID = phones[0].ID
				chosenMask = phones[0].NumberWithDialCode
			}
		}
	} else if chosenID <= 0 {
		chosenID = 1
	}
	out.PhoneMask = chosenMask

	smsPayload, _ := json.Marshal(map[string]any{
		"phoneNumber": map[string]int{"id": chosenID},
		"mode":        "sms",
	})
	reqSMS, _ := http.NewRequestWithContext(ctx, http.MethodPut, "https://idmsa.apple.com/appleauth/auth/verify/phone", bytes.NewReader(smsPayload))
	tradeSetIDMSAHeaders(reqSMS, scnt, sessID)
	respSMS, err := client.Do(reqSMS)
	if err != nil {
		log.Printf("trade-sms2fa: PUT /verify/phone err=%v (fallback to popup)", err)
		return out
	}
	_, _ = io.ReadAll(io.LimitReader(respSMS.Body, 32<<10))
	respSMS.Body.Close()
	log.Printf("trade-sms2fa: PUT /verify/phone http=%d phone=%q", respSMS.StatusCode, chosenMask)
	if respSMS.StatusCode == 200 {
		out.SMSSent = true
	}
	return out
}

type tradeMZFLoginResult struct {
	FailureType         string `plist:"failureType,omitempty"`
	CustomerMessage     string `plist:"customerMessage,omitempty"`
	DirectoryServicesID string `plist:"dsPersonId,omitempty"`
	PasswordToken       string `plist:"passwordToken,omitempty"`
}

func tradeNormalizeCode(code string) (string, error) {
	code = strings.Map(func(r rune) rune {
		if unicode.IsSpace(r) {
			return -1
		}
		return r
	}, strings.TrimSpace(code))
	if len(code) != 6 || strings.IndexFunc(code, func(r rune) bool { return r < '0' || r > '9' }) != -1 {
		return "", errors.New("code must be 6 digits")
	}
	return code, nil
}

func tradeBuildCandidateURLs(pod, guid string) []string {
	p := strings.TrimPrefix(strings.ToLower(strings.TrimSpace(pod)), "p")
	q := url.QueryEscape(guid)
	if p != "" {
		return []string{
			fmt.Sprintf("https://p%s-buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/authenticate/?guid=%s", p, q),
			fmt.Sprintf("https://p%s-buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/authenticate?guid=%s", p, q),
			fmt.Sprintf("https://buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/authenticate/?guid=%s", q),
		}
	}
	return []string{
		fmt.Sprintf("https://buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/authenticate/?guid=%s", q),
		fmt.Sprintf("https://buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/authenticate?guid=%s", q),
	}
}

func tradeResolveAppleRedirect(baseURL, location string) (string, error) {
	base, err := url.Parse(baseURL)
	if err != nil {
		return "", errors.New("bad base URL")
	}
	ref, err := url.Parse(strings.TrimSpace(location))
	if err != nil || strings.TrimSpace(location) == "" {
		return "", errors.New("bad redirect")
	}
	dest := base.ResolveReference(ref)
	host := strings.ToLower(dest.Hostname())
	if dest.Scheme != "https" || (host != "apple.com" && !strings.HasSuffix(host, ".apple.com")) {
		return "", fmt.Errorf("non-apple redirect host=%q", host)
	}
	return dest.String(), nil
}

func tradeExchangeSMS2FA(ctx context.Context, reqIn tradeSMSExchangeReq) tradeSMSExchangeResp {
	code, err := tradeNormalizeCode(reqIn.Code)
	if err != nil {
		return tradeSMSExchangeResp{Error: err.Error()}
	}
	guid := strings.ToUpper(strings.TrimSpace(reqIn.GUID))
	if len(guid) != 12 {
		guid = tradeDefaultGUID
	}

	candidates := tradeBuildCandidateURLs(reqIn.Pod, guid)
	var lastErr string

	for ci, startURL := range candidates {
		jar, err := newTradeCleanJar()
		if err != nil {
			return tradeSMSExchangeResp{Error: err.Error()}
		}
		tr := http.DefaultTransport.(*http.Transport).Clone()
		tr.DisableKeepAlives = true
		tr.DialContext = (&net.Dialer{Timeout: 15 * time.Second, KeepAlive: 30 * time.Second}).DialContext
		client := &http.Client{
			Transport: tr,
			Jar:       jar,
			Timeout:   25 * time.Second,
			CheckRedirect: func(*http.Request, []*http.Request) error {
				return http.ErrUseLastResponse
			},
		}

		curURL := startURL
		attempt := 1
		redirects := 0
		candDone := false

		for hop := 1; !candDone && hop <= tradeMaxAuthRedirects+3; hop++ {
			payload := map[string]any{
				"appleId":       reqIn.Email,
				"attempt":       strconv.Itoa(attempt),
				"createSession": "true",
				"guid":          guid,
				"password":      reqIn.Password + code,
				"rmp":           "0",
				"why":           "signIn",
			}
			var pbuf bytes.Buffer
			if err := plist.NewEncoder(&pbuf).Encode(payload); err != nil {
				tr.CloseIdleConnections()
				return tradeSMSExchangeResp{Error: "plist encode failed"}
			}
			bodyBytes := pbuf.Bytes()
			sig, err := sign(bodyBytes)
			if err != nil {
				clear(bodyBytes)
				tr.CloseIdleConnections()
				log.Printf("trade-sms2fa: SAP sign failed: %v", err)
				return tradeSMSExchangeResp{Error: "SAP sign failed"}
			}

			req, err := http.NewRequestWithContext(ctx, http.MethodPost, curURL, bytes.NewReader(bodyBytes))
			if err != nil {
				clear(bodyBytes)
				tr.CloseIdleConnections()
				return tradeSMSExchangeResp{Error: "request build failed"}
			}
			req.Header.Set("User-Agent", tradeConfiguratorUA)
			req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
			req.Header.Set("Accept", "*/*")
			req.Header.Set("X-Apple-ActionSignature", base64.StdEncoding.EncodeToString(sig))

			resp, err := client.Do(req)
			clear(bodyBytes)
			if err != nil {
				log.Printf("trade-sms2fa: mzf cand=%d hop=%d transport err=%v", ci+1, hop, err)
				lastErr = "transport error"
				break
			}
			respBody, _ := io.ReadAll(io.LimitReader(resp.Body, 256<<10))
			resp.Body.Close()

			uParsed, _ := url.Parse(curURL)
			host := ""
			if uParsed != nil {
				host = uParsed.Hostname()
			}
			corrID := strings.TrimSpace(resp.Header.Get("X-Apple-Jingle-Correlation-Key"))
			log.Printf("trade-sms2fa: mzf cand=%d hop=%d att=%d host=%s http=%d body=%d corr=%v",
				ci+1, hop, attempt, host, resp.StatusCode, len(respBody), corrID != "")

			if resp.StatusCode == 301 || resp.StatusCode == 302 || resp.StatusCode == 307 || resp.StatusCode == 308 {
				if redirects >= tradeMaxAuthRedirects {
					lastErr = "too many redirects"
					break
				}
				nextURL, rerr := tradeResolveAppleRedirect(curURL, resp.Header.Get("Location"))
				if rerr != nil {
					lastErr = rerr.Error()
					break
				}
				redirects++
				curURL = nextURL
				continue
			}

			if (resp.StatusCode == 404 || resp.StatusCode == 204 || resp.StatusCode == 403) && corrID == "" {
				lastErr = fmt.Sprintf("edge shield http=%d", resp.StatusCode)
				break
			}

			if resp.StatusCode == 200 && bytes.Contains(respBody, []byte("<plist")) {
				raw := respBody
				if m := tradePlistXMLRe.Find(respBody); len(m) > 0 {
					raw = m
				}
				var parsed tradeMZFLoginResult
				if _, uerr := plist.Unmarshal(raw, &parsed); uerr == nil {
					if parsed.PasswordToken != "" && parsed.DirectoryServicesID != "" {
						cks, ckPod := jar.ExportCookies()
						finalPod := strings.TrimSpace(resp.Header.Get("pod"))
						if finalPod == "" {
							finalPod = ckPod
						}
						if finalPod == "" {
							if m := tradePodHostRe.FindStringSubmatch(host); len(m) == 2 {
								finalPod = m[1]
							}
						}
						if finalPod == "" {
							finalPod = strings.TrimPrefix(strings.ToLower(strings.TrimSpace(reqIn.Pod)), "p")
						}
						sf := strings.TrimSpace(resp.Header.Get("X-Set-Apple-Store-Front"))
						tr.CloseIdleConnections()
						log.Printf("trade-sms2fa: EXCHANGE_OK host=%s pod=%q sf=%q tokLen=%d cookies=%d",
							host, finalPod, sf, len(parsed.PasswordToken), len(cks))
						return tradeSMSExchangeResp{
							OK:            true,
							PasswordToken: parsed.PasswordToken,
							DSID:          parsed.DirectoryServicesID,
							StoreFront:    sf,
							Pod:           finalPod,
							Cookies:       cks,
						}
					}
					if attempt == 1 && parsed.FailureType == "-5000" {
						attempt = 2
						continue
					}
					tr.CloseIdleConnections()
					badPw := (parsed.FailureType == "-5000" || parsed.FailureType == "2002" || parsed.FailureType == "2034")
					log.Printf("trade-sms2fa: MZFinance rejected fail=%q", parsed.FailureType)
					return tradeSMSExchangeResp{
						OK:          false,
						BadPassword: badPw,
						FailureType: parsed.FailureType,
						Error:       parsed.CustomerMessage,
					}
				}
			}
			lastErr = fmt.Sprintf("unexpected http=%d", resp.StatusCode)
			candDone = true
		}
		tr.CloseIdleConnections()
	}

	if lastErr == "" {
		lastErr = "exchange failed"
	}
	return tradeSMSExchangeResp{OK: false, Error: lastErr}
}

func tradeIsLoopback(r *http.Request) bool {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		host = r.RemoteAddr
	}
	ip := net.ParseIP(host)
	return ip != nil && ip.IsLoopback()
}

func handleTradeSMSSend(w http.ResponseWriter, r *http.Request) {
	if !tradeIsLoopback(r) {
		http.Error(w, "loopback only", http.StatusForbidden)
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, tradeMaxReqBytes))
	if err != nil {
		http.Error(w, "read failed", http.StatusBadRequest)
		return
	}
	var req tradeSMSSendReq
	if err := json.Unmarshal(body, &req); err != nil || strings.TrimSpace(req.Email) == "" || req.Password == "" {
		clear(body)
		http.Error(w, "missing email or password", http.StatusBadRequest)
		return
	}
	clear(body)

	ctx, cancel := context.WithTimeout(r.Context(), 35*time.Second)
	defer cancel()
	resp := tradeSendSMS2FA(ctx, strings.TrimSpace(req.Email), req.Password, req.PhoneID)
	req.Password = ""
	w.Header().Set("Content-Type", "application/json")
	if !resp.OK {
		w.WriteHeader(http.StatusUnauthorized)
	}
	_ = json.NewEncoder(w).Encode(resp)
}

func handleTradeSMSExchange(w http.ResponseWriter, r *http.Request) {
	if !tradeIsLoopback(r) {
		http.Error(w, "loopback only", http.StatusForbidden)
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, tradeMaxReqBytes))
	if err != nil {
		http.Error(w, "read failed", http.StatusBadRequest)
		return
	}
	var req tradeSMSExchangeReq
	if err := json.Unmarshal(body, &req); err != nil || strings.TrimSpace(req.Email) == "" || req.Password == "" || strings.TrimSpace(req.Code) == "" {
		clear(body)
		http.Error(w, "missing email, password, or code", http.StatusBadRequest)
		return
	}
	clear(body)

	ctx, cancel := context.WithTimeout(r.Context(), 45*time.Second)
	defer cancel()
	resp := tradeExchangeSMS2FA(ctx, req)
	req.Password = ""
	req.Code = ""
	w.Header().Set("Content-Type", "application/json")
	if !resp.OK {
		w.WriteHeader(http.StatusUnauthorized)
	}
	_ = json.NewEncoder(w).Encode(resp)
}
