// inodes lists the directory entries of an APFS volume together with their
// inode numbers, and can locate the path that currently holds a given inode.
// It exists to debug volume-group file-ID (".file/id") resolution: a firmlink
// or bookmark stores a file ID, and the question is always "which entry has
// that number, and does it still exist?".
//
//	go run ./cmd/inodes <image> <volume> [dir]
//	go run ./cmd/inodes <image> <volume> -find <id>
package main

import (
	"fmt"
	"os"
	"path"
	"sort"
	"strconv"

	"github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func main() {
	if len(os.Args) < 4 {
		fmt.Fprintln(os.Stderr, "usage: inodes <image> <volume> [dir] | -find <id>")
		os.Exit(2)
	}
	img, sel := os.Args[1], os.Args[2]
	c, closer, err := apfs.OpenImage(img, nil)
	if err != nil {
		panic(err)
	}
	defer closer.Close()
	v, err := c.VolumeBySelector(sel)
	if err != nil {
		panic(err)
	}

	if os.Args[3] == "-find" {
		if len(os.Args) < 5 {
			fmt.Fprintln(os.Stderr, "-find needs an inode number")
			os.Exit(2)
		}
		want, err := strconv.ParseUint(os.Args[4], 0, 64)
		if err != nil {
			panic(err)
		}
		var rec func(dir string, level int)
		rec = func(dir string, level int) {
			des, err := v.ReadDir(dir)
			if err != nil {
				return
			}
			for _, de := range des {
				fi, err := de.Info()
				if err != nil {
					continue
				}
				in, _ := fi.Sys().(*apfs.Inode)
				if in == nil {
					continue
				}
				name := path.Join(dir, de.Name())
				if uint64(in.Identifier) == want {
					fmt.Printf("FOUND id=%d path=%s mode=%o uid=%d gid=%d flags=0x%x\n",
						in.Identifier, name, in.FileMode, in.OwnerIdentifier,
						in.GroupIdentifier, in.BSDFlags)
				}
				if fi.IsDir() && level < 200 {
					rec(name, level+1)
				}
			}
		}
		rec(".", 0)
		return
	}

	dir := os.Args[3]
	des, err := v.ReadDir(dir)
	if err != nil {
		panic(err)
	}
	sort.Slice(des, func(i, j int) bool { return des[i].Name() < des[j].Name() })
	for _, de := range des {
		fi, err := de.Info()
		if err != nil {
			continue
		}
		in, _ := fi.Sys().(*apfs.Inode)
		id := uint64(0)
		if in != nil {
			id = uint64(in.Identifier)
		}
		fmt.Printf("%20d  %s\n", id, de.Name())
	}
}