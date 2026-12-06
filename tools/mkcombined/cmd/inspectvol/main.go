package main

import (
    "fmt"
    "os"
    "github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func main() {
    c, closer, err := apfs.OpenImage(os.Args[1], nil)
    if err != nil { panic(err) }
    defer closer.Close()
    for _, sel := range []string{"role:system", "role:data"} {
        v, err := c.VolumeBySelector(sel)
        if err != nil { fmt.Println(sel, "ERR", err); continue }
        gid, _ := v.VolumeGroupIdentifier()
        in, _ := v.IsInVolumeGroup()
        comp, incomp, ro, _ := v.FeaturesFlags()
        name, _ := v.Superblock.UTF8VolumeName()
        role := ""
        fmt.Printf("%s name=%q role=%s group=%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x inGroup=%v features=%#x incomp=%#x ro=%#x\n",
            sel, name, role, uint32(gid[0])<<24|uint32(gid[1])<<16|uint32(gid[2])<<8|uint32(gid[3]),
            uint16(gid[4])<<8|uint16(gid[5]), uint16(gid[6])<<8|uint16(gid[7]), gid[8], gid[9], gid[10], gid[11], gid[12], gid[13], gid[14], gid[15],
            in, comp, incomp, ro)
    }
}
