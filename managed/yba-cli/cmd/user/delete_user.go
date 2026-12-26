/*
 * Copyright (c) YugabyteDB, Inc.
 */

package user

import (
	"fmt"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// deleteUserCmd represents the user command
var deleteUserCmd = &cobra.Command{
	Use:     "delete",
	Aliases: []string{"remove", "rm"},
	Short:   "Delete a YugabyteDB Anywhere user",
	Long:    "Delete a user in YugabyteDB Anywhere",
	Example: `yba user delete --email <email>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		viper.BindPFlag("force", cmd.Flags().Lookup("force"))
		email, err := cmd.Flags().GetString("email")
		if err != nil {
			util.FatalErr(err)
		}
		if len(email) == 0 {
			cmd.Help()
			util.Fatal("No user email found to delete")
		}
		err = util.ConfirmCommand(
			fmt.Sprintf("Are you sure you want to delete %s: %s", "user", email),
			viper.GetBool("force"))
		if err != nil {
			util.FatalErr(err)
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		email, err := cmd.Flags().GetString("email")
		if err != nil {
			util.FatalErr(err)
		}
		userListRequest := authAPI.ListUsers()

		r, response, err := userListRequest.Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "User", "Delete - List Users")
		}

		if len(r) < 1 {
			util.Fatal(fmt.Sprintf("No users with email: %s found", email))
		}

		var userUUID string
		for _, user := range r {
			if strings.EqualFold(user.GetEmail(), email) {
				userUUID = user.GetUuid()
				break
			}
		}

		deleteUserRequest := authAPI.DeleteUser(userUUID)

		rDelete, response, err := deleteUserRequest.Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "User", "Delete")
		}

		if rDelete.GetSuccess() {
			msg := fmt.Sprintf("The user %s (%s) has been deleted",
				formatter.Colorize(email, formatter.GreenColor), userUUID)

			logrus.Infoln(msg + "\n")
		} else {
			util.Fatal(fmt.Sprintf(
				"An error occurred while removing user %s (%s)",
				email, userUUID))
		}
	},
}

func init() {
	deleteUserCmd.Flags().SortFlags = false
	deleteUserCmd.Flags().StringP("email", "e", "",
		"[Required] The email of the user to be deleted.")
	deleteUserCmd.MarkFlagRequired("email")
	deleteUserCmd.Flags().BoolP("force", "f", false,
		"[Optional] Bypass the prompt for non-interactive usage.")

}
