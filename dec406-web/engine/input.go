package engine

import (
	"bufio"
	"bytes"
	"errors"
	"io"
	"log"
	"net"
)

const maxLine = 64 * 1024 // dec406 events are a few kB at most

// ReadLines ingests one event per line. A line longer than maxLine is
// skipped up to its newline instead of stopping the input.
func ReadLines(r io.Reader, store *Store, source string) {
	br := bufio.NewReaderSize(r, maxLine)
	for {
		line, err := br.ReadSlice('\n')
		if errors.Is(err, bufio.ErrBufferFull) {
			for errors.Is(err, bufio.ErrBufferFull) {
				_, err = br.ReadSlice('\n')
			}
			log.Printf("%s: line longer than %d bytes ignored", source, maxLine)
			if err != nil && !errors.Is(err, bufio.ErrBufferFull) {
				break
			}
			continue
		}
		line = bytes.TrimRight(line, "\r\n")
		if len(line) > 0 {
			if _, ierr := store.Ingest(line); ierr != nil {
				log.Printf("%s: line ignored: %v", source, ierr)
			}
		}
		if err != nil {
			if !errors.Is(err, io.EOF) {
				log.Printf("%s: %v", source, err)
			}
			break
		}
	}
	log.Printf("%s: end of input, no more events from it", source)
}

// ListenUDP ingests one event per datagram until the returned Closer is closed.
func ListenUDP(addr string, store *Store) (io.Closer, error) {
	pc, err := net.ListenPacket("udp", addr)
	if err != nil {
		return nil, err
	}
	log.Printf("listening for events on udp %s", pc.LocalAddr())
	go func() {
		buf := make([]byte, 65535)
		for {
			n, from, err := pc.ReadFrom(buf)
			if err != nil {
				if errors.Is(err, net.ErrClosed) {
					return
				}
				log.Printf("udp: %v", err)
				continue
			}
			// one event per datagram, normally ending with a newline
			line := buf[:n]
			if n > 0 && line[n-1] == '\n' {
				line = line[:n-1]
			}
			if _, err := store.Ingest(line); err != nil {
				log.Printf("udp %s: datagram ignored: %v", from, err)
			}
		}
	}()
	return pc, nil
}
