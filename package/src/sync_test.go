package src

import (
	"os"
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
