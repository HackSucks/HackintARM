package main

import (
    "fmt"
    "os"
    "github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func check(v *apfs.Volume, path string) {
    info, err := v.Stat(path)
    if err != nil { fmt.Printf("  %-45s ERR %v\n", path, err); return }
    in, ok := info.Sys().(*apfs.Inode)
    if !ok { fmt.Printf("  %-45s no-inode\n", path); return }
    fmt.Printf("  %-45s bsdflags=%#08x\n", path, in.BSDFlags)
}

func main() {
    c, closer, err := apfs.OpenImage(os.Args[1], nil)
    if err != nil { panic(err) }
    defer closer.Close()
    for _, sel := range []string{"role:system", "role:data"} {
        v, err := c.VolumeBySelector(sel)
        if err != nil { fmt.Println(sel, "ERR", err); continue }
        n,_ := v.Superblock.UTF8VolumeName()
        fmt.Println("===", sel, n)
        for _, p := range []string{"Users", "private", "Applications", "Library", "usr/local", "Volumes", "opt", "pkg", "cores"} {
            check(v, p)
        }
    }
}
