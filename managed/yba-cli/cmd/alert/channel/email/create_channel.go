/*
 * Copyright (c) YugabyteDB, Inc.
 */

package email

import (
	"fmt"

	"github.com/spf13/cobra"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/alert/channel/channelutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"

	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// createEmailChannelAlertCmd represents the create alert command
var createEmailChannelAlertCmd = &cobra.Command{
	Use:     "create",
	Aliases: []string{"add"},
	Short:   "Create a email alert channel in YugabyteDB Anywhere",
	Long:    "Create a email alert channel in YugabyteDB Anywhere",
	Example: `yba alert channel email create --name <alert-channel-name> \
  --use-default-recipients --use-default-smtp-settings`,
	PreRun: func(cmd *cobra.Command, args []string) {
		channelutil.ValidateChannelUtil(cmd, "create")
	},
	Run: func(cmd *cobra.Command, args []string) {

		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		name, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}

		useDefaultRecipients, err := cmd.Flags().GetBool("use-default-rececipients")
		if err != nil {
			util.FatalErr(err)
		}
		recipients := make([]string, 0)
		if !useDefaultRecipients {
			recipients, err = cmd.Flags().GetStringArray("recipients")
			if err != nil {
				util.FatalErr(err)
			}
			if len(recipients) == 0 {
				util.Fatal("Recipients are required when use-default-recipients is false")
			}
		}

		useDefaultSMTPSettings, err := cmd.Flags().GetBool("use-default-smtp-settings")
		if err != nil {
			util.FatalErr(err)
		}

		reqBody := util.AlertChannelFormData{
			Name: name,
			Params: util.AlertChannelParams{
				ChannelType:         util.GetStringPointer(util.EmailAlertChannelType),
				Recipients:          util.StringSliceFromString(recipients),
				DefaultRecipients:   util.GetBoolPointer(useDefaultRecipients),
				DefaultSmtpSettings: util.GetBoolPointer(useDefaultSMTPSettings),
			},
		}
		if !useDefaultSMTPSettings {
			emailFrom, err := cmd.Flags().GetString("email-from")
			if err != nil {
				util.FatalErr(err)
			}
			if emailFrom == "" {
				util.Fatal("Email from is required when use-default-smtp-settings is false")
			}
			server, err := cmd.Flags().GetString("smtp-server")
			if err != nil {
				util.FatalErr(err)
			}
			if server == "" {
				util.Fatal("SMTP server is required when use-default-smtp-settings is false")
			}
			port, err := cmd.Flags().GetInt("smtp-port")
			if err != nil {
				util.FatalErr(err)
			}
			if port == -1 {
				util.Fatal("SMTP port is required when use-default-smtp-settings is false")
			}
			useSSL, err := cmd.Flags().GetBool("use-ssl")
			if err != nil {
				util.FatalErr(err)
			}
			useTLS, err := cmd.Flags().GetBool("use-tls")
			if err != nil {
				util.FatalErr(err)
			}
			smtpUsername, err := cmd.Flags().GetString("smtp-username")
			if err != nil {
				util.FatalErr(err)
			}
			smtpPassword, err := cmd.Flags().GetString("smtp-password")
			if err != nil {
				util.FatalErr(err)
			}
			params := reqBody.GetParams()
			params.SetSmtpData(ybaclient.SmtpData{
				EmailFrom:    util.GetStringPointer(emailFrom),
				SmtpServer:   util.GetStringPointer(server),
				SmtpPort:     util.GetInt32Pointer(int32(port)),
				UseSSL:       util.GetBoolPointer(useSSL),
				UseTLS:       util.GetBoolPointer(useTLS),
				SmtpUsername: util.GetStringPointer(smtpUsername),
				SmtpPassword: util.GetStringPointer(smtpPassword),
			})
			reqBody.SetParams(params)
		}

		channelutil.CreateChannelUtil(authAPI, "Alert Channel: Email", name, reqBody)

	},
}

func init() {
	createEmailChannelAlertCmd.Flags().SortFlags = false

	createEmailChannelAlertCmd.Flags().Bool("use-default-rececipients", false,
		"[Optional] Use default recipients for alert channel. (default false)")
	createEmailChannelAlertCmd.Flags().StringArray("recipients", []string{},
		fmt.Sprintf(
			"[Optional] Recipients for alert channel. Can be provided as separate flags or "+
				"as comma-separated values. %s",
			formatter.Colorize(
				"Required when use-default-recipients is false",
				formatter.GreenColor,
			),
		),
	)
	createEmailChannelAlertCmd.Flags().Bool("use-default-smtp-settings", false,
		"[Optional] Use default SMTP settings for alert channel. "+
			"Values of smtp-server, smtp-port, email-from, smtp-username, smtp-password, "+
			"use-ssl, use-tls are used if false. (default false)")

	createEmailChannelAlertCmd.Flags().String("smtp-server", "",
		fmt.Sprintf(
			"[Optional] SMTP server for alert channel. %s",
			formatter.Colorize(
				"Required when use-default-smtp-settings is false",
				formatter.GreenColor,
			),
		),
	)
	createEmailChannelAlertCmd.Flags().Int("smtp-port", -1,
		fmt.Sprintf(
			"[Optional] SMTP port for alert channel. %s",
			formatter.Colorize(
				"Required when use-default-smtp-settings is false",
				formatter.GreenColor,
			),
		),
	)
	createEmailChannelAlertCmd.Flags().String("email-from", "",
		fmt.Sprintf(
			"[Optional] SMTP email 'from' address. %s",
			formatter.Colorize(
				"Required when use-default-smtp-settings is false",
				formatter.GreenColor,
			),
		),
	)
	createEmailChannelAlertCmd.Flags().String("smtp-username", "",
		"[Optional] SMTP username.")
	createEmailChannelAlertCmd.Flags().String("smtp-password", "",
		"[Optional] SMTP password.")
	createEmailChannelAlertCmd.MarkFlagsRequiredTogether("smtp-username", "smtp-password")

	createEmailChannelAlertCmd.Flags().Bool("use-ssl", false,
		"[Optional] Use SSL for SMTP connection. (default false)")
	createEmailChannelAlertCmd.Flags().Bool("use-tls", false,
		"[Optional] Use TLS for SMTP connection. (default false)")
}
