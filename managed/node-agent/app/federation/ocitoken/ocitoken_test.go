// Copyright (c) YugabyteDB, Inc.

package ocitoken

import (
	"context"
	"encoding/base64"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
	"unicode/utf8"
)

const (
	validJWT = "eyJhbGciOiJSUzI1NiJ9.eyJzdWIiOiJ4In0.c2ln"
	canary   = "CANARY-SECRET-VALUE" // stands for a credential: must never reach an error
)

type fakeSigner struct {
	err    error
	signed int
}

func (s *fakeSigner) Sign(r *http.Request) error {
	s.signed++
	r.Header.Set("Authorization", "Signature test")
	return s.err
}

func TestValidateIdentityDomainURL(t *testing.T) {
	bare := "idcs-abc123.identity.oraclecloud.com"
	host := "https://" + bare
	for u, ok := range map[string]bool{
		host: true, host + ":443": true, "https://idcs-abc123.identity.oraclegovcloud.com": true,
		"": false, bare: false, "http://" + bare: false, "https://user@" + bare: false,
		host + "/": false, host + tokenPath: false, host + ":8443": false, host + "?x=1": false,
		host + " evil.example": false, "https://localhost": false, "https://-" + bare: false,
		"https://" + strings.Repeat("a", 64) + ".oraclecloud.com": false,
	} {
		if err := ValidateIdentityDomainURL(u); (err == nil) != ok {
			t.Errorf("%q: want valid=%t, got %v", u, ok, err)
		}
	}
	if e, err := TokenEndpoint(host + ":443"); err != nil || e != host+":443/oauth2/v1/token" {
		t.Errorf("endpoint = %q, %v", e, err)
	}
	if _, err := TokenEndpoint(host + "/"); err == nil {
		t.Error("TokenEndpoint must validate the URL")
	}
}

// Errors relay only the status and sanitised, bounded OAuth fields: the body may hold a token.
func TestExchange(t *testing.T) {
	status, hits, body := 0, 0, ""
	srv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		hits++
		form := r.PostFormValue
		if r.Method != http.MethodPost || r.URL.Path != tokenPath ||
			r.Header.Get("Authorization") != "Signature test" ||
			r.Header.Get("Content-Type") != "application/x-www-form-urlencoded;charset=utf-8" ||
			form("grant_type") != "urn:ietf:params:oauth:grant-type:token-exchange" ||
			form("scope") != "urn:opc:idm:__myscopes__" ||
			form("requested_token_type") != "urn:ietf:params:oauth:token-type:access_token" {
			t.Errorf("unexpected request %s %s %v %v", r.Method, r.URL.Path, r.Header, r.PostForm)
		}
		w.Header().Set("Location", "/elsewhere") // followed only if the client honours redirects
		w.WriteHeader(status)
		_, _ = w.Write([]byte(body))
	}))
	defer srv.Close()
	client := NewClient()
	client.Transport = srv.Client().Transport
	for _, c := range []struct {
		name, body string
		status     int
		want       string // the token, or a fragment of the error
	}{
		{"access_token", `{"access_token":"` + validJWT + `"}`, 200, validJWT},
		{"token", `{"token":"` + validJWT + `"}`, 200, validJWT},
		{"redirect", `{"access_token":"` + validJWT + `"}`, 307, "HTTP 307"},
		{"oauth error", `{"error":"invalid_client","error_description":"bad","access_token":"` +
			canary + `","secret":"` + canary + `"}`, 401, "HTTP 401: invalid_client bad"},
		{"error not json", "<html>" + canary + "</html>", 502, "HTTP 502"},
		{"error multi-line and oversized", `{"error":"x\nforged log line","error_description":"` +
			strings.Repeat("A", 5000) + `"}`, 400, "HTTP 400: x forged log line"},
		{"not json", `<<<`, 200, "no usable token"},
		{"not a jwt", `{"access_token":"not-a-jwt"}`, 200, "no usable token"},
		{"whitespace", `{"access_token":"aaa.bbb.ccc ddd"}`, 200, "no usable token"},
		{"too large", `{"access_token":"aaa.` + strings.Repeat("b", maxTokenBytes) + `.ccc"}`, 200,
			"no usable token"},
	} {
		status, body, hits = c.status, c.body, 0
		signer := &fakeSigner{}
		token, err := Exchange(context.Background(), client, signer, srv.URL+tokenPath)
		if signer.signed != 1 || hits != 1 {
			t.Errorf("%s: signed %d times, sent %d times, want once", c.name, signer.signed, hits)
		}
		if err == nil && token != c.want {
			t.Errorf("%s: token = %q, want %q", c.name, token, c.want)
		} else if msg := fmt.Sprint(err); err != nil && (!strings.Contains(msg, c.want) ||
			strings.Contains(msg, canary) || strings.Contains(msg, "\n") || len(msg) >= 400) {
			t.Errorf("%s: unsafe or wrong error %q, want %q", c.name, msg, c.want)
		}
	}
	hits, signer := 0, &fakeSigner{err: errors.New("no instance principal")}
	_, err := Exchange(context.Background(), client, signer, srv.URL+tokenPath)
	if err == nil || !strings.Contains(err.Error(), "no instance principal") || hits != 0 {
		t.Errorf("a signing failure must be reported and send nothing: %v, sent %d", err, hits)
	}
}

func TestErrorDetailNeverSplitsAMultiByteCharacter(t *testing.T) {
	for pad := 0; pad < 3; pad++ { // "€" is 3 bytes: cut at a boundary and at each inner byte
		desc := strings.Repeat("A", maxDetailBytes-3-pad) + strings.Repeat("€", 10)
		got := strings.TrimPrefix(errorDetail(tokenResponse{ErrorDescription: desc}), ": ")
		if !utf8.ValidString(got) || len(got) > maxDetailBytes {
			t.Errorf("pad=%d: want valid UTF-8 within %d bytes, got %q", pad, maxDetailBytes, got)
		}
	}
}

func TestReadTokenFile(t *testing.T) {
	path := filepath.Join(t.TempDir(), "token.jwt")
	if _, err := ReadTokenFile(path); err == nil {
		t.Error("a missing file must be an error")
	}
	big := strings.Repeat("a", maxTokenBytes+1)
	for content, want := range map[string]string{"\n" + validJWT + "\n": validJWT, big: ""} {
		if err := os.WriteFile(path, []byte(content), 0600); err != nil {
			t.Fatal(err)
		}
		if got, err := ReadTokenFile(path); got != want || (err == nil) != (want != "") {
			t.Errorf("read %q, %v; want %q", got, err, want)
		}
	}
}

// RFC 7519 allows a fractional exp; anything malformed is an error, never a panic.
func TestRequireLifetime(t *testing.T) {
	now, floor := time.Unix(1_800_000_000, 0), 30*time.Minute
	jwt := func(payload string) string {
		return "eyJhbGciOiJSUzI1NiJ9." + base64.RawURLEncoding.EncodeToString([]byte(payload)) + "."
	}
	expIn := func(d time.Duration, frac string) string {
		return jwt(fmt.Sprintf(`{"exp":%d%s}`, now.Add(d).Unix(), frac))
	}
	for _, c := range []struct {
		token string
		min   time.Duration
		want  string // "" when the token is good enough, else an error fragment
	}{
		{expIn(time.Hour, ""), floor, ""},
		{expIn(floor, ""), floor, ""},
		{expIn(10*time.Minute, ""), floor, "valid for 10m0s, shorter than the 30m0s " +
			"needed between refreshes; raise the access token lifetime"},
		{expIn(-time.Minute, ""), floor, "valid for -1m0s"},
		{expIn(time.Hour, ".5"), floor, ""},
		{expIn(time.Hour, ".5"), 2 * time.Hour, "shorter than the 2h0m0s"},
		{"", floor, "lifetime"}, {"abc", floor, "lifetime"}, {"abc.def", floor, "lifetime"},
		{"a.b.c.d", floor, "lifetime"}, {"aaa.!!!.ccc", floor, "lifetime"},
		{jwt("not json"), floor, "lifetime"}, {jwt(`{"sub":"x"}`), floor, "lifetime"},
		{jwt(`{"exp":0}`), floor, "lifetime"}, {jwt(`{"exp":"soon"}`), floor, "lifetime"},
	} {
		err := RequireLifetime(c.token, c.min, now)
		if (err == nil) != (c.want == "") || !strings.Contains(fmt.Sprint(err), c.want) {
			t.Errorf("RequireLifetime(%q, %s) = %v, want %q", c.token, c.min, err, c.want)
		}
	}
}
