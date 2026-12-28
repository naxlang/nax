package src

import (
	"fmt"
	cp "github.com/otiai10/copy"
	"os"
	"os/user"
	"path/filepath"
	"strings"
)

var (
	handled           = make(map[string]bool)
	localSources      = make(map[string]string) // where a local package in the sources dir was copied from
	packageSourcesDir = ""
)

func Sync() {
	// 初始化 home dir
	initPackageDir()

	// 执行命令所在目录应当存在 package.toml 文件
	workdir, err := os.Getwd()
	if err != nil {
		throw("cannot get workdir, err=%v", err)
	}
	SyncPackage(workdir)
}

// ~/.nax/package/sources
// ~/.nax/package/caches
func initPackageDir() {
	u, err := user.Current()
	if err != nil {
		throw("cannot get current user, err=%v", err)
	}
	homeDir := u.HomeDir
	if homeDir == "" {
		throw("cannot get home dir")
	}

	packageSourcesDir = fmt.Sprintf("%s/.nax/package/sources", homeDir)
	err = os.MkdirAll(packageSourcesDir, 0755)
	if err != nil {
		throw("cannot create dir=%v, err=%v", packageSourcesDir, err)
	}

	packageCachesDir := fmt.Sprintf("%s/.nax/package/caches", homeDir)
	err = os.MkdirAll(packageCachesDir, 0755)
	if err != nil {
		throw("cannot create dir=%v, err=%v", packageCachesDir, err)
	}
}

// SyncPackage syncs what the package in dir depends on. The path of a local dependency starts at the dir of the package that
// names it, so a package finds its own no matter who depends on it.
func SyncPackage(dir string) {
	// 已经处理过的 package 避免重复处理
	if _, ok := handled[dir]; ok {
		return
	}
	handled[dir] = true

	// - 判断 package.toml 文件是否存在
	configFile := filepath.Join(dir, PackageFile)
	p, err := Parser(configFile)
	if err != nil {
		throw("file=%s parser err=%v", configFile, err)
	}

	// 循环便利下载依赖
	for key, dep := range p.Dependencies {
		if dep.Version == "" {
			throw("version cannot be empty")
		}

		depDir := ""
		if dep.Type == DependencyTypeGit {
			depDir = SyncGit(dep.Url, dep.Version)
		} else if dep.Type == DependencyTypeLocal {
			depDir = dep.Path
			if depDir != "" && !filepath.IsAbs(depDir) {
				depDir = filepath.Join(dir, depDir)
			}
			SyncLocal(key, depDir, dep.Version)
		} else {
			throw("unknown dependency type=%v", dep.Type)
		}

		// 递归
		SyncPackage(depDir)
	}
}

func SyncLocal(packageKey, path, version string) string {
	if path == "" || version == "" {
		throw("path or version cannot be empty")
	}

	// 检查目录是否存在
	if !dirExists(path) {
		throw("path=%v not exists", path)
	}

	dst := dstDir(packageKey, version)
	if dst == "" || dst == "/" || dst == "~" {
		throw("dst=%v is invalid", dst)
		return ""
	}
	if !strings.HasPrefix(dst, packageSourcesDir) {
		throw("dst=%v is invalid", dst)
		return ""
	}

	// the sources dir has one place for a name and a version, a second package must not replace the first
	source, err := filepath.EvalSymlinks(path)
	if err != nil {
		throw("cannot resolve path=%v, err=%v", path, err)
	}
	if old, ok := localSources[dst]; ok && old != source {
		throw("%v and %v are both named %v@%v", old, source, packageKey, version)
	}
	localSources[dst] = source

	if dirExists(dst) {
		err := os.RemoveAll(dst)
		if err != nil {
			throw("cannot remove dir=%v, err=%v", dst, err)
		}
	}

	// 将 path 目录 copy 到 dst
	opt := cp.Options{
		Skip: func(info os.FileInfo, src, dest string) (bool, error) {
			return strings.HasSuffix(src, ".git"), nil
		},
	}
	err = cp.Copy(path, dst, opt)
	if err != nil {
		throw("cannot copy path=%v to dst=%v, err=%v", path, dst, err)
	}

	log("sync local success dst=%v", dst)
	return dst
}

func SyncGit(url, version string) string {
	if url == "" || version == "" {
		throw("url or version cannot be empty")
	}

	// - url 合法检测(不能携带 http 或者 https 前缀)
	if strings.HasPrefix(url, "http://") || strings.HasPrefix(url, "https://") {
		throw("url=%v cannot start with http or https", url)
	}

	dst := dstDir(url, version)
	packageFile := fmt.Sprintf("%s/%s", dst, PackageFile)

	if !dirExists(dst) || !fileExists(packageFile) {
		err := gitPull(url, version, dst)
		if err != nil {
			throw("git pull failed %v", err)
		}
		log("sync git success dst=%v", dst)
	} else {
		log("sync git exists dst=%v ", dst)
	}

	return dst
}
