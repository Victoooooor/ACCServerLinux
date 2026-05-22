package main

import (
	"io"
	"net"
)

type TCPProxy struct {
	listenSpec, upstream string
	onInbound            func()
	ln                   net.Listener
}

func NewTCPProxy(listenSpec, upstream string, onInbound func()) *TCPProxy {
	return &TCPProxy{listenSpec: listenSpec, upstream: upstream, onInbound: onInbound}
}
func (p *TCPProxy) LocalAddr() string { return p.ln.Addr().String() }
func (p *TCPProxy) Close()            { p.ln.Close() }

func (p *TCPProxy) Start() error {
	var err error
	if p.ln, err = net.Listen("tcp", p.listenSpec); err != nil {
		return err
	}
	go func() {
		for {
			c, err := p.ln.Accept()
			if err != nil {
				return
			}
			if p.onInbound != nil {
				p.onInbound()
			}
			go p.pipe(c)
		}
	}()
	return nil
}

func (p *TCPProxy) pipe(client net.Conn) {
	defer client.Close()
	up, err := net.Dial("tcp", p.upstream)
	if err != nil {
		return
	}
	defer up.Close()
	go io.Copy(up, client)
	io.Copy(client, up)
}
