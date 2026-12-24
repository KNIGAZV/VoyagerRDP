//go:build !windows

package main

import "fmt"

func main() {
	fmt.Println("VoyagerRDP is a Windows GUI executable. Build with GOOS=windows GOARCH=amd64.")
}
