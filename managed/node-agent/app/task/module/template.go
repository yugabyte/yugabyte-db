// Copyright (c) YugabyteDB, Inc.

package module

import (
	"context"
	"encoding/base64"
	"fmt"
	"io/fs"
	"node-agent/util"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/nikolalohinski/gonja/v2"
	"github.com/nikolalohinski/gonja/v2/config"
	"github.com/nikolalohinski/gonja/v2/exec"
	"github.com/nikolalohinski/gonja/v2/loaders"
)

// Custom filters for Gonja templating engine.
var customFilterFunctions = map[string]exec.FilterFunction{
	"split_string":  splitString,
	"bool":          convertBool,
	"base64_encode": base64Encode,
}

// Custom tests for Gonja templating engine.
// The original ones do not handle type coercion between strings and booleans.
var customTestFunctions = map[string]exec.TestFunction{
	"true":  matchBool(true),  // This adds "x is true" in the template.
	"false": matchBool(false), // This adds "x is false" in the template.
}

func init() {
	filters := gonja.DefaultEnvironment.Filters
	for name, fnc := range customFilterFunctions {
		if err := filters.Register(name, fnc); err != nil {
			util.FileLogger().
				Fatalf(context.TODO(), "Error registering custom filter %s: %s", name, err.Error())
		}
	}
	tests := gonja.DefaultEnvironment.Tests
	for name, fnc := range customTestFunctions {
		register := tests.Register
		if tests.Exists(name) {
			// gonja 2.9+ has truthiness-based "true"/"false" tests; ours must win.
			register = tests.Replace
		}
		if err := register(name, fnc); err != nil {
			util.FileLogger().
				Fatalf(context.TODO(), "Error registering custom test %s: %s", name, err.Error())
		}
	}
}

// Custom filter to split a comma separated string into a list.
func splitString(e *exec.Evaluator, in *exec.Value, params *exec.VarArgs) *exec.Value {
	if in.IsError() {
		return in
	}
	separator := ","
	if !params.First().IsNil() {
		separator = params.First().String()
	}
	value := in.String()
	value = strings.Trim(value, "\"")
	tokens := strings.Split(value, separator)
	for i := range tokens {
		tokens[i] = strings.TrimSpace(tokens[i])
	}
	return exec.AsValue(tokens)
}

// Custom filter to convert a value to boolean with type coercion.
func convertBool(e *exec.Evaluator, in *exec.Value, params *exec.VarArgs) *exec.Value {
	if in.IsError() {
		return in
	}
	if in.IsBool() {
		return in
	}
	if in.IsString() {
		b, err := strconv.ParseBool(strings.TrimSpace(in.String()))
		if err == nil {
			return exec.AsValue(b)
		}
	}
	// Let the template engine handle the error.
	return exec.AsValue(in.Bool())
}

// base64Encode safely embeds arbitrary strings in generated shell scripts.
func base64Encode(e *exec.Evaluator, in *exec.Value, params *exec.VarArgs) *exec.Value {
	if in.IsError() {
		return in
	}
	return exec.AsValue(base64.StdEncoding.EncodeToString([]byte(in.String())))
}

// Custom test to match boolean values with type coercion.
func matchBool(target bool) exec.TestFunction {
	return exec.TestFunction(
		func(ctx *exec.Context, in *exec.Value, params *exec.VarArgs) (bool, error) {
			b, ok := asBoolIfPossible(in.Interface())
			if !ok {
				return false, nil
			}
			return b == target, nil
		},
	)
}

// Helper function to convert interface{} to bool if possible.
func asBoolIfPossible(val interface{}) (bool, bool) {
	if b, ok := val.(bool); ok {
		return b, true
	}
	if str, ok := val.(string); ok {
		parsed, err := strconv.ParseBool(str)
		if err == nil {
			return parsed, true
		}
	}
	return false, false
}

// createTemplate creates a Gonja template from the given path and the optional config.
func createTemplate(templatePath string, templateConfig *config.Config) (*exec.Template, error) {
	loader, err := loaders.NewFileSystemLoader(path.Dir(templatePath))
	if err != nil {
		return nil, err
	}
	if templateConfig == nil {
		templateConfig = gonja.DefaultConfig
	}
	return exec.NewTemplate(
		path.Base(templatePath),
		templateConfig,
		loader,
		gonja.DefaultEnvironment,
	)
}

func CopyFile(
	ctx context.Context,
	values map[string]any,
	templateSubpath, destination string,
	mod fs.FileMode,
	username string,
) (string, error) {
	userDetail, err := util.UserInfo(username)
	if err != nil {
		return "", err
	}
	templatePath := templateSubpath
	if !filepath.IsAbs(templateSubpath) {
		templatePath = filepath.Join(util.TemplateDir(), templateSubpath)
	}
	util.FileLogger().Infof(ctx, "Resolving template file %s", templatePath)
	output, err := ResolveTemplate(ctx, values, templatePath)
	if err != nil {
		util.FileLogger().Errorf(ctx, "Resolution failed for template file %s", templatePath)
		return "", err
	}
	output = strings.TrimSpace(output)
	file, err := os.OpenFile(destination, os.O_TRUNC|os.O_RDWR|os.O_CREATE, mod)
	if err != nil {
		util.FileLogger().Errorf(ctx, "Error in creating file %s - %s", destination, err.Error())
		return "", err
	}
	defer file.Close()
	if !userDetail.IsCurrent {
		err = file.Chown(int(userDetail.UserID), int(userDetail.GroupID))
		if err != nil {
			util.FileLogger().
				Errorf(ctx, "Error in changing file owner %s - %s", destination, err.Error())
			return "", err
		}
	}
	_, err = file.WriteString(output)
	if err != nil {
		return "", err
	}
	return output, nil
}

// installFileScript writes its stdin to $1 with mode $2. It reads the descriptor it inherits
// instead of reopening /dev/stdin: when a root node-agent runs it as another user, that pipe is
// root's, and the user may read it but not open it again by path. The content goes to a new file
// beside $1 that is renamed over it, so a link at $1 is replaced rather than written through.
const installFileScript = `t=$(mktemp "$1.XXXXXX") || exit 1
if cat >"$t" && chmod "$2" "$t" && mv -f "$t" "$1"; then exit 0; fi
rm -f "$t"
exit 1`

// InstallFile renders a template, requiring every variable it uses, and installs the result at
// destination with mode mod. Unlike CopyFile, the write runs as username (through sudo when sudo
// is true), so a root node-agent never writes for that user through a path the user controls.
func InstallFile(
	ctx context.Context,
	values map[string]any,
	templateSubpath, destination string,
	mod fs.FileMode,
	username string,
	sudo bool,
) error {
	templatePath := templateSubpath
	if !filepath.IsAbs(templateSubpath) {
		templatePath = filepath.Join(util.TemplateDir(), templateSubpath)
	}
	output, err := ResolveTemplateStrict(ctx, values, templatePath, true)
	if err != nil {
		return err
	}
	args := []string{
		util.DefaultShell, "-c", installFileScript, "install-file",
		destination, fmt.Sprintf("%04o", mod.Perm()),
	}
	if sudo {
		args = append([]string{"sudo"}, args...)
	}
	cmdInfo := &CommandInfo{
		User:   username,
		Cmd:    args[0],
		Args:   args[1:],
		Stdin:  strings.NewReader(strings.TrimSpace(output)),
		StdErr: util.NewBuffer(MaxBufferCapacity),
	}
	if err := cmdInfo.RunCmd(ctx); err != nil {
		return fmt.Errorf("could not install %s: %w - %s", destination, err, cmdInfo.StdErr.String())
	}
	return nil
}

func ResolveTemplate(
	ctx context.Context,
	values map[string]any,
	templatePath string,
) (string, error) {
	return ResolveTemplateStrict(ctx, values, templatePath, false /*strictUndefined*/)
}

// ResolveTemplateStrict resolves the template with an option for strict undefined variables.
// Setting strict is useful for catching missing variables.
func ResolveTemplateStrict(
	ctx context.Context,
	values map[string]any,
	templatePath string,
	strictUndefined bool,
) (string, error) {
	templateConfig := gonja.DefaultConfig
	if strictUndefined {
		templateConfig = config.New()
		templateConfig.StrictUndefined = true
	}
	tpl, err := createTemplate(templatePath, templateConfig)
	if err != nil {
		return "", err
	}
	return tpl.ExecuteToString(exec.NewContext(values))
}
