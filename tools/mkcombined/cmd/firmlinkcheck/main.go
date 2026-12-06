// firmlinkcheck verifies both ends of every entry in the System volume's
// /usr/share/firmlinks against the image's System and Data volumes.
//
// The kernel logs "Found N firmlinks" after skipping entries it cannot
// resolve, but APFSContainerVolumeGroupGetFirmlinks (the user client Finder
// and DesktopServices call) fails the whole query on the first unresolvable
// name.  This tool shows exactly which end is missing or unmarked.
//
//	go run ./cmd/firmlinkcheck <image>
package main

import (
	"fmt"
	"os"
	"strings"

	"github.com/deploymenttheory/go-apfs-v2/pkg/apfs"
)

func flags(v *apfs.Volume, path string) (uint32, bool, error) {
	fi, err := v.Stat(path)
	if err != nil {
		return 0, false, err
	}
	in, _ := fi.Sys().(*apfs.Inode)
	if in == nil {
		return 0, false, fmt.Errorf("no inode")
	}
	return in.BSDFlags, fi.IsDir(), nil
}

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: firmlinkcheck <image>")
		os.Exit(2)
	}
	c, closer, err := apfs.OpenImage(os.Args[1], nil)
	if err != nil {
		panic(err)
	}
	defer closer.Close()
	sys, err := c.VolumeBySelector("role:system")
	if err != nil {
		panic(err)
	}
	data, err := c.VolumeBySelector("role:data")
	if err != nil {
		panic(err)
	}
	buf, err := sys.ReadFile("usr/share/firmlinks")
	if err != nil {
		panic(err)
	}
	bad := 0
	for _, line := range strings.Split(string(buf), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		fields := strings.Fields(line)
		if len(fields) != 2 {
			continue
		}
		src := strings.TrimPrefix(fields[0], "/")
		dst := strings.TrimPrefix(fields[1], "/")
		sf, sdir, serr := flags(sys, src)
		df, ddir, derr := flags(data, dst)
		xattrs, _ := sys.Xattrs(src)
		_, hasEA := xattrs["com.apple.fs.firmlink"]
		status := "ok"
		if serr != nil {
			status = "SYSTEM-MISSING"
			bad++
		} else if !sdir || sf&0x00800000 == 0 || !hasEA {
			status = "SYSTEM-BAD"
			bad++
		}
		if derr != nil {
			status += " DATA-MISSING"
			bad++
		} else if !ddir || df&0x00800000 == 0 {
			status += " DATA-BAD"
			bad++
		}
		fmt.Printf("%-14s %-52s sys=%v/0x%x/ea=%v data=%v/0x%x  %s\n",
			status, src, serr == nil, sf, hasEA, derr == nil, df, status)
	}
	fmt.Printf("problems: %d\n", bad)
}