// Datadog-agent-style UDP reader: one goroutine, blocking conn.ReadFrom in a loop (comp/dogstatsd/listeners/udp.go).
// Tracks -Q tags: prints lost_inferred, loss_runs, and receive gaps >= 1 ms. A watcher closes the socket after 300 ms of silence.
package main

import (
	"bytes"
	"fmt"
	"net"
	"os"
	"sync/atomic"
	"time"
)

func num(b []byte) (v int64, rest []byte) {
	i := 0
	for i < len(b) && b[i] >= '0' && b[i] <= '9' { v = v*10 + int64(b[i]-'0'); i++ }
	return v, b[i:]
}

func main() {
	conn, err := net.ListenPacket("udp", "127.0.0.1:8125")
	if err != nil { panic(err) }
	var lastNs atomic.Int64
	go func() {
		for { time.Sleep(50 * time.Millisecond); l := lastNs.Load(); if l != 0 && time.Now().UnixNano()-l > 300e6 { conn.Close(); return } }
	}()
	if v := os.Getenv("RCVBUF"); v != "" { var b int; fmt.Sscanf(v, "%d", &b); conn.(*net.UDPConn).SetReadBuffer(b) } // dogstatsd_so_rcvbuf
	buf := make([]byte, 8192)
	var next [16]int64; var seen [16]bool
	var rx, lost, runs, stalls, lines int64
	var last time.Time
	for {
		n, _, err := conn.ReadFrom(buf)
		if err != nil { break }
		now := time.Now()
		if !last.IsZero() && now.Sub(last) >= time.Millisecond { stalls++ }
		last = now; lastNs.Store(now.UnixNano())
		lines += int64(bytes.Count(buf[:n], []byte{'\n'})) // metrics received, tagged or not
		for p := buf[:n]; len(p) > 0; { // one tagged metric per line
			i := bytes.Index(p, []byte("#s:")); if i < 0 { break }
			th, r := num(p[i+3:]); if len(r) < 3 || th > 15 { break }
			q, r2 := num(r[3:]) // skip ",q:"
			p = r2
			rx++
			if seen[th] && q > next[th] { lost += q - next[th]; runs++ }
			seen[th] = true; next[th] = q + 1
		}
	}
	fmt.Printf("srv dgrams=%d lost_inferred=%d loss_runs=%d stalls_ge_1ms=%d metrics=%d\n", rx, lost, runs, stalls, lines)
}
