// apfsuuid IMAGE - print the APFS *system* volume's UUID, the value XNU's
// IOKitBSDInit matches an IOMedia against for /chosen boot-uuid.
package main

import (
	"fmt"
	"os"

	"github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func main() {
	if len(os.Args) != 2 {
		fmt.Fprintln(os.Stderr, "usage: apfsuuid IMAGE")
		os.Exit(2)
	}
	c, closer, err := apfs.OpenImage(os.Args[1], nil)
	if err != nil {
		fmt.Fprintln(os.Stderr, "apfsuuid:", err)
		os.Exit(1)
	}
	defer closer.Close()
	vols, err := c.Volumes()
	if err != nil {
		fmt.Fprintln(os.Stderr, "apfsuuid:", err)
		os.Exit(1)
	}
	var fallback *apfs.Volume
	for _, v := range vols {
		role, _ := v.Role()
		if fallback == nil {
			fallback = v
		}
		if role == apfs.VolumeRoleSystem {
			u, err := v.Identifier()
			if err != nil {
				fmt.Fprintln(os.Stderr, "apfsuuid:", err)
				os.Exit(1)
			}
			fmt.Printf("%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X\n",
				u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
				u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15])
			return
		}
	}
	if fallback != nil {
		u, _ := fallback.Identifier()
		fmt.Printf("%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X\n",
			u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
			u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15])
		return
	}
	fmt.Fprintln(os.Stderr, "apfsuuid: no volumes")
	os.Exit(1)
}
