package main

import (
	"fmt"
	"os"
	"strconv"

	"github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func main() {
	c, closer, err := apfs.OpenImage(os.Args[1], nil)
	if err != nil {
		panic(err)
	}
	defer closer.Close()
	for i := 0; i < 16; i++ {
		vol, err := c.VolumeBySelector(strconv.Itoa(i))
		if err != nil {
			break
		}
		id, _ := vol.Identifier()
		gid, _ := vol.VolumeGroupIdentifier()
		role, _ := vol.RoleString()
		fmt.Printf("vol %d role=%-8s uuid=%08X-%04X-%04X-%04X-%012X group=%08X-%04X-%04X-%04X-%012X\n",
			i, role,
			id[0:4], id[4:6], id[6:8], id[8:10], id[10:16],
			gid[0:4], gid[4:6], gid[6:8], gid[8:10], gid[10:16])
	}
}
