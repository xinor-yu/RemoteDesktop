// Command netproxy is the QA weak-network injector for PROTO-1 relay tests.
//
// It listens on -listen and forwards every accepted TCP connection to -target,
// injecting the impairments requested on the command line. All impairment
// knobs are independent and combinable:
//
//	-delay-ms   one-way added latency applied to every forwarded chunk
//	-jitter-ms  uniform random extra delay in [0, jitter]
//	-loss-pct   per-chunk loss probability in [0,100]
//	-rate-kbps  per-direction bandwidth cap in kilobits/s (0 = unlimited)
//	-loss-mode  chunk (drop bytes) | reset (RST the connection on a loss event)
//
// The proxy is byte-transparent otherwise: no framing, no parsing, both
// directions, half-close preserved.
//
// IMPORTANT (see scenarios.md): TCP is a reliable byte stream. Dropping bytes
// in "chunk" mode does NOT mimic real packet loss (which the kernel would
// retransmit); it produces a corrupted stream. Use it to prove that the
// application detects/handles corruption and timeouts, and use "reset" mode or
// a blackout for realistic loss behaviour. Never call loopback results
// "real WAN" tests.
package main

import (
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"math"
	"math/rand"
	"net"
	"os"
	"os/signal"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

type config struct {
	listen   string
	target   string
	delayMs  int
	jitterMs int
	lossPct  float64
	rateKbps int
	lossMode string
	seed     int64
	bufBytes int
}

type stats struct {
	conns   atomic.Int64
	active  atomic.Int64
	upBytes atomic.Int64
	downBytes atomic.Int64
	dropped atomic.Int64
	errs    atomic.Int64
}

type bucket struct {
	rate   float64 // bytes per second, <=0 means unlimited
	burst  float64
	tokens float64
	last   time.Time
}

func newBucket(bytesPerSec float64) *bucket {
	if bytesPerSec <= 0 {
		return nil
	}
	burst := math.Max(bytesPerSec/10, 1460)
	return &bucket{rate: bytesPerSec, burst: burst, tokens: burst, last: time.Now()}
}

// wait blocks until n bytes may be sent. n is capped by burst in practice
// (read buffer is 16 KiB and burst >= 64 KiB), but the loop keeps it safe.
func (b *bucket) wait(n int) {
	if b == nil || n <= 0 {
		return
	}
	remaining := float64(n)
	for remaining > 0 {
		chunk := math.Min(remaining, b.burst)
		for {
			now := time.Now()
			elapsed := now.Sub(b.last).Seconds()
			b.last = now
			b.tokens = math.Min(b.burst, b.tokens+elapsed*b.rate)
			if b.tokens >= chunk {
				b.tokens -= chunk
				break
			}
			need := (chunk - b.tokens) / b.rate
			time.Sleep(time.Duration(need * float64(time.Second)))
		}
		remaining -= chunk
	}
}

type impairment struct {
	delay    time.Duration
	jitter   time.Duration
	lossPct  float64
	lossMode string
	rnd      *rand.Rand
}

func (im *impairment) nextDelay() time.Duration {
	if im.jitter <= 0 {
		return im.delay
	}
	return im.delay + time.Duration(im.rnd.Int63n(int64(im.jitter)+1))
}

func (im *impairment) lost() bool {
	if im.lossPct <= 0 {
		return false
	}
	return im.rnd.Float64()*100.0 < im.lossPct
}

type proxy struct {
	cfg   config
	log   *log.Logger
	st    stats
	mu    sync.Mutex
	conns map[net.Conn]struct{}
}

func (p *proxy) track(c net.Conn, add bool) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if add {
		p.conns[c] = struct{}{}
	} else {
		delete(p.conns, c)
	}
}

func (p *proxy) closeAll() {
	p.mu.Lock()
	list := make([]net.Conn, 0, len(p.conns))
	for c := range p.conns {
		list = append(list, c)
	}
	p.mu.Unlock()
	for _, c := range list {
		_ = c.Close()
	}
}

func (p *proxy) serve(ln net.Listener) error {
	for {
		c, err := ln.Accept()
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return nil
			}
			var ne net.Error
			if errors.As(err, &ne) && ne.Timeout() {
				continue
			}
			return err
		}
		go p.handle(c)
	}
}

func (p *proxy) handle(client net.Conn) {
	p.st.conns.Add(1)
	p.st.active.Add(1)
	defer p.st.active.Add(-1)
	p.track(client, true)
	defer p.track(client, false)
	defer client.Close()

	start := time.Now()
	upstream, err := net.DialTimeout("tcp", p.cfg.target, 5*time.Second)
	if err != nil {
		p.st.errs.Add(1)
		p.log.Printf("dial_failed target=%s err=%v", p.cfg.target, err)
		return
	}
	p.track(upstream, true)
	defer p.track(upstream, false)
	defer upstream.Close()

	if tc, ok := client.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
	}
	if tc, ok := upstream.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
	}

	seed := p.cfg.seed
	if seed == 0 {
		seed = time.Now().UnixNano()
	}
	delay := time.Duration(p.cfg.delayMs) * time.Millisecond
	jitter := time.Duration(p.cfg.jitterMs) * time.Millisecond
	upImp := &impairment{delay: delay, jitter: jitter, lossPct: p.cfg.lossPct, lossMode: p.cfg.lossMode, rnd: rand.New(rand.NewSource(seed))}
	downImp := &impairment{delay: delay, jitter: jitter, lossPct: p.cfg.lossPct, lossMode: p.cfg.lossMode, rnd: rand.New(rand.NewSource(seed + 1))}

	var bps float64
	if p.cfg.rateKbps > 0 {
		bps = float64(p.cfg.rateKbps) * 1000 / 8
	}
	upBucket := newBucket(bps)
	downBucket := newBucket(bps)

	local := client.RemoteAddr().String()
	p.log.Printf("conn_open peer=%s target=%s delay_ms=%d jitter_ms=%d loss_pct=%.1f rate_kbps=%d loss_mode=%s",
		local, p.cfg.target, p.cfg.delayMs, p.cfg.jitterMs, p.cfg.lossPct, p.cfg.rateKbps, p.cfg.lossMode)

	var wg sync.WaitGroup
	wg.Add(2)
	go func() { defer wg.Done(); p.pump(upstream, client, "c2s", upImp, upBucket, &p.st.upBytes) }()
	go func() { defer wg.Done(); p.pump(client, upstream, "s2c", downImp, downBucket, &p.st.downBytes) }()
	wg.Wait()

	_ = client.Close()
	_ = upstream.Close()
	p.log.Printf("conn_close peer=%s dur_ms=%d", local, time.Since(start).Milliseconds())
}

// pump copies src -> dst applying this direction's impairments. On EOF it
// half-closes dst so the peer still receives the remaining bytes.
func (p *proxy) pump(dst, src net.Conn, dir string, im *impairment, b *bucket, counter *atomic.Int64) {
	buf := make([]byte, 16*1024)
	for {
		n, err := src.Read(buf)
		if n > 0 {
			if im.lost() {
				p.st.dropped.Add(int64(n))
				p.log.Printf("drop dir=%s bytes=%d mode=%s", dir, n, im.lossMode)
				if im.lossMode == "reset" {
					if tc, ok := src.(*net.TCPConn); ok {
						_ = tc.SetLinger(0) // RST instead of FIN
					}
					_ = dst.Close()
					_ = src.Close()
					return
				}
				// chunk mode: the bytes are simply not forwarded
			} else {
				if delay := im.nextDelay(); delay > 0 {
					time.Sleep(delay)
				}
				b.wait(n)
				if _, werr := dst.Write(buf[:n]); werr != nil {
					p.st.errs.Add(1)
					p.log.Printf("write_failed dir=%s err=%v", dir, werr)
					return
				}
				counter.Add(int64(n))
			}
		}
		if err != nil {
			if !errors.Is(err, io.EOF) {
				var ne net.Error
				if !(errors.As(err, &ne) && ne.Timeout()) {
					p.st.errs.Add(1)
					p.log.Printf("read_failed dir=%s err=%v", dir, err)
				}
			}
			if tc, ok := dst.(*net.TCPConn); ok {
				_ = tc.CloseWrite()
			} else {
				_ = dst.Close()
			}
			return
		}
	}
}

func (p *proxy) printStats() {
	p.log.Printf("stats conns=%d active=%d up_bytes=%d down_bytes=%d dropped=%d errors=%d",
		p.st.conns.Load(), p.st.active.Load(), p.st.upBytes.Load(), p.st.downBytes.Load(), p.st.dropped.Load(), p.st.errs.Load())
}

func main() {
	cfg := config{}
	flag.StringVar(&cfg.listen, "listen", "127.0.0.1:17443", "TCP listen address")
	flag.StringVar(&cfg.target, "target", "", "TCP target address (required), e.g. 127.0.0.1:17443")
	flag.IntVar(&cfg.delayMs, "delay-ms", 0, "one-way added latency in milliseconds")
	flag.IntVar(&cfg.jitterMs, "jitter-ms", 0, "uniform random extra latency in milliseconds, [0,jitter-ms]")
	flag.Float64Var(&cfg.lossPct, "loss-pct", 0, "per-chunk loss probability 0..100")
	flag.IntVar(&cfg.rateKbps, "rate-kbps", 0, "per-direction bandwidth cap in kbit/s (0=unlimited)")
	flag.StringVar(&cfg.lossMode, "loss-mode", "chunk", "loss behaviour: chunk|reset")
	flag.Int64Var(&cfg.seed, "seed", 0, "PRNG seed (0 = time based)")
	flag.IntVar(&cfg.bufBytes, "buf", 16*1024, "read buffer size in bytes")
	flag.Parse()


	logger := log.New(os.Stderr, fmt.Sprintf("netproxy[%d] ", os.Getpid()), log.LstdFlags|log.Lmicroseconds)

	if cfg.target == "" {
		logger.Printf("fatal: -target is required")
		flag.Usage()
		os.Exit(2)
	}
	if cfg.lossPct < 0 || cfg.lossPct > 100 {
		logger.Printf("fatal: -loss-pct must be 0..100")
		os.Exit(2)
	}
	if cfg.lossMode != "chunk" && cfg.lossMode != "reset" {
		logger.Printf("fatal: -loss-mode must be chunk or reset")
		os.Exit(2)
	}
	if cfg.rateKbps < 0 {
		logger.Printf("fatal: -rate-kbps must be >= 0")
		os.Exit(2)
	}
	if cfg.delayMs < 0 || cfg.jitterMs < 0 {
		logger.Printf("fatal: -delay-ms / -jitter-ms must be >= 0")
		os.Exit(2)
	}

	ln, err := net.Listen("tcp", cfg.listen)
	if err != nil {
		logger.Printf("fatal: listen %s: %v", cfg.listen, err)
		os.Exit(1)
	}

	p := &proxy{cfg: cfg, log: logger, conns: make(map[net.Conn]struct{})}
	logger.Printf("start listen=%s target=%s delay_ms=%d jitter_ms=%d loss_pct=%.1f rate_kbps=%d loss_mode=%s",
		ln.Addr().String(), cfg.target, cfg.delayMs, cfg.jitterMs, cfg.lossPct, cfg.rateKbps, cfg.lossMode)

	done := make(chan struct{})
	go func() {
		defer close(done)
		if err := p.serve(ln); err != nil {
			logger.Printf("serve_error err=%v", err)
		}
	}()

	sig := make(chan os.Signal, 1)
	signal.Notify(sig, os.Interrupt, syscall.SIGTERM)

	select {
	case s := <-sig:
		logger.Printf("shutdown signal=%v", s)
	case <-done:
		logger.Printf("listener_closed")
	}

	_ = ln.Close()
	p.closeAll()
	time.Sleep(150 * time.Millisecond)
	p.printStats()
	logger.Printf("stopped")
}

