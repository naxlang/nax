package src

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"github.com/stretchr/testify/assert"
)

func TestHomeDir(t *testing.T) {
	initPackageDir()
	assert.NotEmpty(t, packageSourcesDir)
}

// app -> lib at ../lib, lib -> part at part: neither path starts where npkg runs for the other
func TestLocalPathStartsAtItsPackage(t *testing.T) {
	root := t.TempDir()
	write := func(dir, dependencies string) {
		assert.NoError(t, os.MkdirAll(filepath.Join(root, dir), 0755))
		config := "name = \"x\"\nversion = \"1.0.0\"\ntype = \"lib\"\n[dependencies]\n" + dependencies
		assert.NoError(t, os.WriteFile(filepath.Join(root, dir, PackageFile), []byte(config), 0644))
	}
	write("app", `lib = { type = "local", version = "v1", path = "../lib" }`)
	write("lib", `part = { type = "local", version = "v1", path = "part" }`)
	write("lib/part", "")

	packageSourcesDir = filepath.Join(root, "sources")
	SyncPackage(filepath.Join(root, "app"))
	assert.FileExists(t, filepath.Join(packageSourcesDir, "lib@v1", PackageFile))
	assert.FileExists(t, filepath.Join(packageSourcesDir, "part@v1", PackageFile))
}

// a and b each have a part@v1 of their own, there is one place for it. An error ends npkg, so it runs in a process of its own
func TestLocalPackagesOfOneName(t *testing.T) {
	if root := os.Getenv("NPKG_TEST_ROOT"); root != "" {
		packageSourcesDir = filepath.Join(root, "sources")
		SyncLocal("part", filepath.Join(root, "a/part"), "v1")
		SyncLocal("part", filepath.Join(root, "b/../a/part"), "v1")
		SyncLocal("part", filepath.Join(root, "b/part"), "v1")
		return
	}

	root := t.TempDir()
	for _, dir := range []string{"a/part", "b/part"} {
		assert.NoError(t, os.MkdirAll(filepath.Join(root, dir), 0755))
	}
	cmd := exec.Command(os.Args[0], "-test.run=TestLocalPackagesOfOneName")
	cmd.Env = append(os.Environ(), "NPKG_TEST_ROOT="+root)
	output, err := cmd.CombinedOutput()
	assert.Error(t, err)
	assert.Contains(t, string(output), "b/part are both named part@v1")
}
