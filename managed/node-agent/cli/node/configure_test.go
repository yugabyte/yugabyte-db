// Copyright (c) YugabyteDB, Inc.

package node

import (
	"context"
	"fmt"
	"node-agent/util"
	"slices"
	"testing"

	"github.com/spf13/cobra"
)

type testDisplayInterface struct {
	id   string
	name string
}

func (i testDisplayInterface) Id() string {
	return i.id
}

func (i testDisplayInterface) String() string {
	return fmt.Sprintf("ID: %s, Name: %s", i.id, i.name)
}

func (i testDisplayInterface) Name() string {
	return i.name
}

func TestDisplaceInterfaces(t *testing.T) {
	testData := []testDisplayInterface{
		{
			id:   "1",
			name: "display1",
		},
		{
			id:   "2",
			name: "display2",
		},
	}
	iFaces := displayInterfaces(context.TODO(), testData)
	for i, iFace := range iFaces {
		if iFace.Id() != testData[i].id {
			t.Fatalf("Expected %s, found %s", testData[i].id, iFace.Id())
		}
		if iFace.Name() != testData[i].name {
			t.Fatalf("Expected %s, found %s", testData[i].name, iFace.Name())
		}
	}
}

func TestStoreTLSCipherSuites(t *testing.T) {
	// CurrentConfig() lives under $HOME/node-agent; keep it off any real install.
	t.Setenv("HOME", t.TempDir())
	// The installer and YNP pass one comma-separated value, which a stringArray would not split.
	SetupConfigureCommand(&cobra.Command{})
	if flagType := configureCmd.PersistentFlags().Lookup("tls_cipher_suites").Value.Type(); flagType != "stringSlice" {
		t.Fatalf("--tls_cipher_suites is a %s, want stringSlice", flagType)
	}
	const gcm = "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256"
	const gcm256 = "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384"
	config := util.CurrentConfig()
	tests := []struct {
		name string
		args []string
		want []string
	}{
		// Without the flag, what YBA set earlier is kept.
		{"not given", []string{}, []string{gcm256}},
		{
			"comma-separated",
			[]string{"--tls_cipher_suites", gcm + ", " + gcm256},
			[]string{gcm, gcm256},
		},
		{
			"repeated",
			[]string{"--tls_cipher_suites", gcm, "--tls_cipher_suites", gcm256 + "," + gcm},
			[]string{gcm, gcm256},
		},
		// Empty resets to Go's default suites.
		{"empty", []string{"--tls_cipher_suites", ""}, []string{}},
		// The form the installer's install command always passes.
		{"empty with =", []string{"--tls_cipher_suites="}, []string{}},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			if err := config.Update(util.NodeAgentTLSCipherSuitesKey, []string{gcm256}); err != nil {
				t.Fatalf("Failed to set the initial value - %s", err.Error())
			}
			cmd := &cobra.Command{}
			cmd.Flags().StringSlice("tls_cipher_suites", []string{}, "")
			if err := cmd.Flags().Parse(test.args); err != nil {
				t.Fatalf("Failed to parse %q - %s", test.args, err.Error())
			}
			storeTLSCipherSuites(context.Background(), cmd)
			got := config.StringSlice(util.NodeAgentTLSCipherSuitesKey)
			if !slices.Equal(got, test.want) {
				t.Fatalf("Stored %q, want %q", got, test.want)
			}
		})
	}
}
