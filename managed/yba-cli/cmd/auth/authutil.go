/*
 * Copyright (c) YugabyteDB, Inc.
 */

package auth

import (
	"bufio"
	"fmt"
	"net/url"
	"os"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/session"
)

func authWriteConfigFile(r ybaclient.SessionInfo) {
	err := viper.WriteConfig()
	if err != nil {
		if _, ok := err.(viper.ConfigFileNotFoundError); ok {
			logrus.Info("No config was found a new one will be created.\n")
			//Try to create the file
			err = viper.SafeWriteConfig()
			if err != nil {
				util.Fatal("Error when writing new config file: " + err.Error() + ".\n" +
					"In case of permission errors, please run yba with --config or --directory " +
					"flag to set the path.")

			}
		} else {
			util.Fatal("Error when writing config file: " + err.Error() + ".")
		}
	}
	configFileUsed := viper.GetViper().ConfigFileUsed()
	if len(configFileUsed) > 0 {
	} else {
		configFileUsed = "$HOME/.yba-cli/.yba-cli.yaml"
	}
	logrus.Info(
		formatter.Colorize(
			fmt.Sprintf("Configuration file '%v' successfully updated.\n",
				configFileUsed), formatter.GreenColor))

	sessionCtx := formatter.Context{
		Command: "auth",
		Output:  os.Stdout,
		Format:  session.NewSessionFormat(viper.GetString("output")),
	}

	session.Write(sessionCtx, []ybaclient.SessionInfo{r})
}

// InitializeAuthenticatedSession initializes the auth client
func InitializeAuthenticatedSession(url *url.URL, apiToken string, showToken bool) {
	// this was established using authToken
	authAPI, err := ybaAuthClient.NewAuthAPIClientInitialize(url, apiToken)
	if err != nil {
		util.FatalErr(err)
	}
	r, response, err := authAPI.GetSessionInfo().Execute()
	if err != nil {
		logrus.Debugf("Full HTTP response: %v\n", response)
		util.FatalHTTPError(response, err, "Get Session Info", "Read")

	}

	util.CheckAndDereference(r, "An error occurred while getting session info")

	authAPI.IsCLISupported()

	// Fetch Customer UUID
	err = authAPI.GetCustomerUUID()
	if err != nil {
		util.FatalErr(err)
	}
	logrus.Debugf("Fetched Customer UUID without errors.\n")

	viper.GetViper().Set("apiToken", apiToken)
	if !showToken {
		apiToken = util.MaskObject(apiToken)
	}
	r.SetApiToken(apiToken)
	viper.GetViper().Set("user-uuid", r.GetUserUUID())

	authWriteConfigFile(*r)
}

// ViperVariablesInAuth sets the viper variables for host, insecure and ca-cert
func ViperVariablesInAuth(cmd *cobra.Command, force bool) *url.URL {
	hostConfig := viper.GetString("host")
	var caCertPath, host string
	var useInsecure bool
	var url *url.URL
	if !force {
		fmt.Printf("Enter Host [%s]: ", hostConfig)
		// Prompt for the host
		reader := bufio.NewReader(os.Stdin)
		input, err := reader.ReadString('\n')
		if err != nil {
			util.Fatal("Could not read host: " + err.Error())
		}
		// If the input is just a newline, use the default value
		if input == "\n" {
			input = hostConfig + "\n"
		}
		host = strings.TrimSpace(input)
		if len(host) == 0 {
			if util.IsEmptyString(hostConfig) {
				util.Fatal("Host cannot be empty.")
			} else {
				host = hostConfig
			}
		}

		url, err = ybaAuthClient.ParseURL(host)
		if err != nil {
			util.FatalErr(err)
		}

		if url.Scheme == util.HTTPSURLScheme {
			fmt.Print("Connect insecurely without verifying TLS certificate? [y/N]: ")

			reader := bufio.NewReader(os.Stdin)
			insecureInput, err := reader.ReadString('\n')
			if err != nil {
				util.Fatal("Could not read input: " + err.Error())
			}

			insecureInput = strings.TrimSpace(strings.ToLower(insecureInput))
			useInsecure = (insecureInput == "y" || insecureInput == "yes")

			if !useInsecure {
				fmt.Print("Enter path to CA certificate file: ")
				caInput, err := reader.ReadString('\n')
				if err != nil {
					util.Fatal("Could not read CA cert path: " + err.Error())
				}
				caCertPath = strings.TrimSpace(caInput)

				if caCertPath == "" {
					util.Fatal("CA certificate path cannot be empty when using secure connection.")
				}
			}
		}
	} else {
		hostFlag, err := cmd.Flags().GetString("host")
		if err != nil {
			util.FatalErr(err)
		}
		// If the host is empty
		if strings.Compare(hostFlag, "http://localhost:9000") == 0 {
			if util.IsEmptyString(hostConfig) {
				host = hostFlag
			} else {
				host = hostConfig
			}
		} else {
			host = hostFlag
		}
		url, err = ybaAuthClient.ParseURL(host)
		if err != nil {
			util.FatalErr(err)
		}
		if url.Scheme == util.HTTPSURLScheme {
			useInsecure = false
			if cmd.Flags().Changed("insecure") {
				useInsecure, err = cmd.Flags().GetBool("insecure")
				if err != nil {
					util.FatalErr(err)
				}
			}
			if !useInsecure {
				caCertPath, err = cmd.Flags().GetString("ca-cert")
				if err != nil {
					util.FatalErr(err)
				}
				if caCertPath == "" {
					util.Fatal("CA certificate path cannot be empty when using secure connection.")
				}
			}
		} else {
			if !useInsecure {
				errMessage := "Invalid or missing value provided for 'insecure'. Setting it to 'true'.\n"
				logrus.Error(formatter.Colorize(errMessage, formatter.YellowColor))
			}
			useInsecure = true
		}
	}
	viper.GetViper().Set("host", &host)
	viper.GetViper().Set("insecure", &useInsecure)
	viper.GetViper().Set("ca-cert", &caCertPath)

	return url

}
