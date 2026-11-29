package main

import (
	"fmt"
	"os"
	"strings"

	"github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func main() {
	img := os.Args[1]
	sel := os.Args[2]
	c, closer, err := apfs.OpenImage(img, nil)
	if err != nil {
		panic(err)
	}
	defer closer.Close()
	vol, err := c.VolumeBySelector(sel)
	if err != nil {
		panic(err)
	}
	for _, p := range os.Args[3:] {
		if strings.HasPrefix(p, "cat:") {
			data, err := vol.ReadFile(strings.TrimPrefix(p, "cat:"))
			if err != nil {
				fmt.Printf("cat %s: %v\n", p, err)
				continue
			}
			os.Stdout.Write(data)
			continue
		}
		if strings.HasPrefix(p, "info:") {
			fe, err := vol.FileEntryByPath(strings.TrimPrefix(p, "info:"))
			if err != nil {
				fmt.Printf("info %s: %v\n", p, err)
				continue
			}
			in := fe.Inode
			fmt.Printf("%s mode=%o uid=%d gid=%d size=%d\n", p, in.FileMode, in.OwnerIdentifier, in.GroupIdentifier, in.DataStreamSize)
			continue
		}
		fmt.Printf("== %s ==\n", p)
		ents, err := vol.ReadDir(p)
		if err != nil {
			fmt.Printf("  %v\n", err)
			continue
		}
		for _, e := range ents {
			fmt.Printf("  %s dir=%v\n", e.Name(), e.IsDir())
		}
	}
}
