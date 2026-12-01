package main

import (
	"fmt"
	"os"

	"github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func walk(vol *apfs.Volume, dir string) {
	des, err := vol.ReadDir(dir)
	if err != nil {
		fmt.Printf("ERR %q: %v\n", dir, err)
		return
	}
	for _, de := range des {
		name := de.Name()
		full := name
		if dir != "." {
			full = dir + "/" + name
		}
		if name == "" {
			fmt.Printf("EMPTY entry in dir %q (isdir=%v)\n", dir, de.IsDir())
		}
		if de.IsDir() {
			walk(vol, full)
		}
	}
}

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
	walk(vol, ".")
	fmt.Println("done")
}
