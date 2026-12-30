/*
 * Copyright (c) YugabyteDB, Inc.
 */

package group

import (
	"fmt"
	"os"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/rbac/rbacutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	groupmapping "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/groups"
)

// UpdateParams holds the parameters for updating a group
type UpdateParams struct {
	groupName                 string
	roleResourceDefinition    []string
	addRoleResourceDefinition []string
	removeRoles               []string
}

// ListGroupMappingUtil executes the list groupMapping command
func ListGroupMappingUtil(groupMappingCode string, groupMappingName string) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
	groupList := getGroupList(authAPI, groupMappingCode, groupMappingName)
	printGroupList(authAPI, groupList)
}

// CreateGroupUtil executes the create groupMapping command
func CreateGroupUtil(cmd *cobra.Command, groupName string, roles []string, authCode string) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
	groupList := getGroupList(authAPI, "", groupName)
	if len(groupList) > 0 {
		logrus.Fatal(formatter.Colorize(
			fmt.Sprintf(
				"Group %s already exists. Please use update command to update it.\n",
				groupList[0].GetGroupIdentifier(),
			),
			formatter.RedColor,
		))
	}
	roleDefinitions := rbacutil.BuildNewRoleResourceDefinitionV2(authAPI, roles)
	requestBody := []ybav2client.AuthGroupToRolesMapping{
		*ybav2client.NewAuthGroupToRolesMapping(groupName, authCode, roleDefinitions),
	}
	response, err := authAPI.UpdateGroupMappings().AuthGroupToRolesMapping(requestBody).Execute()
	if err != nil {
		errMessage := util.ErrorFromHTTPResponse(response, err, "Group", "Create")
		logrus.Fatalf("%s\n", formatter.Colorize(errMessage.Error(), formatter.RedColor))
	}
	logrus.Info(
		fmt.Sprintf(
			"Group %s created successfully\n",
			formatter.Colorize(groupName, formatter.GreenColor),
		),
	)
	groupList = getGroupList(authAPI, "", groupName)
	printGroupList(authAPI, groupList)
}

// UpdateGroupUtil executes the update groupMapping command
func UpdateGroupUtil(params UpdateParams) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
	group := updateGroup(authAPI, params)
	logrus.Info(
		fmt.Sprintf(
			"Group %s updated successfully\n",
			formatter.Colorize(group.GetGroupIdentifier(), formatter.GreenColor),
		),
	)
	// Print the group by UUID: a name lookup could match a group added since the update.
	for _, g := range getGroupList(authAPI, "", group.GetGroupIdentifier()) {
		if g.GetUuid() == group.GetUuid() {
			printGroupList(authAPI, []ybav2client.AuthGroupToRolesMapping{g})
		}
	}
}

// updateGroup sends the role changes for the one group that params names, and returns it.
func updateGroup(
	authAPI *ybaAuthClient.AuthAPIClient,
	params UpdateParams,
) ybav2client.AuthGroupToRolesMapping {
	group := mustGetOneGroup(authAPI, params.groupName, false)
	if len(params.roleResourceDefinition) > 0 {
		group.SetRoleResourceDefinitions(
			rbacutil.BuildNewRoleResourceDefinitionV2(authAPI, params.roleResourceDefinition))
	} else {
		if len(params.removeRoles) > 0 {
			existingRoles := group.GetRoleResourceDefinitions()
			roleSetToRemove := make(map[string]struct{}, len(params.removeRoles))
			for _, roleToRemove := range params.removeRoles {
				roleSetToRemove[roleToRemove] = struct{}{}
			}
			filteredRoles := existingRoles[:0]
			for _, role := range existingRoles {
				if _, found := roleSetToRemove[role.GetRoleUuid()]; !found {
					if rbacutil.IsSystemRole(authAPI, role.GetRoleUuid(), "Authentication: Group Mapping") {
						role.ResourceGroup = nil
					}
					filteredRoles = append(filteredRoles, role)
				}
			}
			group.SetRoleResourceDefinitions(filteredRoles)
		}
		if len(params.addRoleResourceDefinition) > 0 {
			group.SetRoleResourceDefinitions(
				rbacutil.ModifyExistingRoleResourceDefinitionV2(
					authAPI,
					params.addRoleResourceDefinition,
					group.GetRoleResourceDefinitions(),
				),
			)
		}
	}
	// Reset the creation date
	group.CreationDate = nil
	response, err := authAPI.UpdateGroupMappings().AuthGroupToRolesMapping(
		[]ybav2client.AuthGroupToRolesMapping{group}).Execute()
	if err != nil {
		errMessage := util.ErrorFromHTTPResponse(response, err, "Group", "Update")
		logrus.Fatalf("%s\n", formatter.Colorize(errMessage.Error(), formatter.RedColor))
	}
	return group
}

// DeleteGroupUtil executes the delete groupMapping command
func DeleteGroupUtil(cmd *cobra.Command, groupName string) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
	group := mustGetOneGroup(authAPI, groupName, true)
	response, err := authAPI.DeleteGroupMappings(group.GetUuid()).Execute()
	if err != nil {
		errMessage := util.ErrorFromHTTPResponse(response, err, "Group", "Delete")
		logrus.Fatalf("%s\n", formatter.Colorize(errMessage.Error(), formatter.RedColor))
	}
	logrus.Info(
		fmt.Sprintf(
			"Group %s deleted successfully\n",
			formatter.Colorize(group.GetGroupIdentifier(), formatter.GreenColor),
		),
	)
}

// Utility functions
func getGroupList(
	authAPI *ybaAuthClient.AuthAPIClient,
	groupMappingCode string,
	groupMappingName string,
) []ybav2client.AuthGroupToRolesMapping {
	rList, response, err := authAPI.ListMappings().Execute()
	if err != nil {
		callSite := "Group"
		errMessage := util.ErrorFromHTTPResponse(response, err, callSite, "List")
		logrus.Fatalf("%s\n", formatter.Colorize(errMessage.Error(), formatter.RedColor))
	}
	// Return the full list if both name and code are empty
	if util.IsEmptyString(groupMappingName) &&
		util.IsEmptyString(groupMappingCode) {
		return rList
	}
	return filterGroups(rList, groupMappingCode, groupMappingName)
}

// filterGroups matches names without case, as YBA does: create with another case
// would otherwise replace the existing group's roles. Create upper-cases the auth code,
// so the code match ignores case too.
func filterGroups(
	groups []ybav2client.AuthGroupToRolesMapping,
	groupMappingCode string,
	groupMappingName string,
) []ybav2client.AuthGroupToRolesMapping {
	var r []ybav2client.AuthGroupToRolesMapping
	for _, groupMapping := range groups {
		if (util.IsEmptyString(groupMappingName) ||
			strings.EqualFold(groupMapping.GetGroupIdentifier(), groupMappingName)) &&
			(util.IsEmptyString(groupMappingCode) ||
				strings.EqualFold(groupMapping.GetType(), groupMappingCode)) {
			r = append(r, groupMapping)
		}
	}
	return r
}

func printGroupList(
	authAPI *ybaAuthClient.AuthAPIClient,
	groupList []ybav2client.AuthGroupToRolesMapping) {
	roleListRequest := authAPI.ListRoles()
	rolesList, response, err := roleListRequest.Execute()
	if err != nil {
		errMessage := util.ErrorFromHTTPResponse(response, err, "Role", "List")
		logrus.Fatalf("%s\n", formatter.Colorize(errMessage.Error(), formatter.RedColor))
	}
	roleMap := make(map[string]string)
	for _, availableRole := range rolesList {
		roleMap[availableRole.GetRoleUUID()] = strings.TrimSpace(availableRole.GetName())
	}
	groupMappingCtx := formatter.Context{
		Command: "list",
		Output:  os.Stdout,
		Format:  groupmapping.NewGroupMappingFormat(viper.GetString("output")),
	}
	if len(groupList) < 1 {
		if util.IsOutputType(formatter.TableFormatKey) {
			logrus.Info("No group mappings found\n")
		} else {
			logrus.Info("[]\n")
		}
		return
	}
	groupmapping.Write(groupMappingCtx, groupList, &roleMap)
}

// mustGetOneGroup exits unless pickOneGroup finds exactly one group.
func mustGetOneGroup(
	authAPI *ybaAuthClient.AuthAPIClient,
	groupName string,
	preferExactCase bool,
) ybav2client.AuthGroupToRolesMapping {
	group, err := pickOneGroup(getGroupList(authAPI, "", groupName), groupName, preferExactCase)
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	return group
}

// pickOneGroup returns the only match, or with preferExactCase the only exact-case one.
// Only delete allows it: it goes by UUID, but update finds the group by name without case.
func pickOneGroup(
	matches []ybav2client.AuthGroupToRolesMapping,
	groupName string,
	preferExactCase bool,
) (ybav2client.AuthGroupToRolesMapping, error) {
	switch len(matches) {
	case 0:
		return ybav2client.AuthGroupToRolesMapping{}, fmt.Errorf("Group %s not found", groupName)
	case 1:
		return matches[0], nil
	}
	var exact []ybav2client.AuthGroupToRolesMapping
	names := make([]string, 0, len(matches))
	for _, g := range matches {
		if g.GetGroupIdentifier() == groupName {
			exact = append(exact, g)
		}
		names = append(names, fmt.Sprintf("%s (%s)", g.GetGroupIdentifier(), g.GetType()))
	}
	if preferExactCase && len(exact) == 1 {
		return exact[0], nil
	}
	return ybav2client.AuthGroupToRolesMapping{}, fmt.Errorf(
		"Group name %s matches more than one group: %s",
		groupName,
		strings.Join(names, ", "),
	)
}
