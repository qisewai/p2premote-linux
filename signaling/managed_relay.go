package main

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"errors"
	"fmt"
	"log"
	"net"
	"net/netip"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/pion/turn/v4"
)

const turnRealm = "p2premote"
const machineTURNIdle = 15 * time.Minute

type managedIceServer struct {
	URLs       []string `json:"urls"`
	Username   string   `json:"username,omitempty"`
	Credential string   `json:"credential,omitempty"`
}

type managedRelay struct {
	server   *turn.Server
	address  string
	stunURLs []string
	secret   string
	mu       sync.Mutex
	grants   map[string]time.Time
}

type managedRelayConfig struct {
	bind, advertise  netip.Addr
	port, publicPort int
	minPort, maxPort int
	portMap          string
	stunURLs         []string
}

// mappedRelay binds the local port while returning its public NAT endpoint to Pion.
type mappedRelay struct {
	bind, advertise netip.Addr
	ports           map[int]int
}

func (r *mappedRelay) Validate() error {
	// The address and port map are validated before the listeners are opened.
	return nil
}

func (r *mappedRelay) AllocatePacketConn(network string, publicPort int) (net.PacketConn, net.Addr, error) {
	if publicPort != 0 {
		localPort, ok := r.ports[publicPort]
		if !ok {
			return nil, nil, errors.New("requested UDP relay port has no NAT mapping")
		}
		return r.listen(network, publicPort, localPort)
	}
	for publicPort, localPort := range r.ports {
		conn, addr, err := r.listen(network, publicPort, localPort)
		if err == nil {
			return conn, addr, nil
		}
	}
	return nil, nil, errors.New("no mapped UDP relay port is available")
}

func (r *mappedRelay) listen(network string, publicPort, localPort int) (net.PacketConn, net.Addr, error) {
	conn, err := listenTURNPacket(network, netip.AddrPortFrom(r.bind, uint16(localPort)))
	if err != nil {
		return nil, nil, err
	}
	return conn, &net.UDPAddr{IP: r.advertise.AsSlice(), Port: publicPort}, nil
}

func listenTURNPacket(network string, addr netip.AddrPort) (*net.UDPConn, error) {
	conn, err := net.ListenUDP(network, net.UDPAddrFromAddrPort(addr))
	if err != nil {
		return nil, err
	}
	// Video keyframes arrive as bursts. The kernel caps the request at the host limit.
	if err := conn.SetReadBuffer(1 << 20); err != nil {
		log.Printf("TURN UDP receive buffer: %v", err)
	}
	return conn, nil
}

func (r *mappedRelay) AllocateConn(string, int) (net.Conn, net.Addr, error) {
	return nil, nil, errors.New("TCP relay allocations are unsupported")
}

func parseRelayPortMap(spec string, turnPort, publicTURNPort int) (map[int]int, error) {
	ports := make(map[int]int)
	localPorts := make(map[int]bool)
	for _, pair := range strings.Split(spec, ",") {
		publicText, localText, found := strings.Cut(strings.TrimSpace(pair), ":")
		public, publicErr := strconv.ParseUint(publicText, 10, 16)
		local, localErr := strconv.ParseUint(localText, 10, 16)
		publicPort, localPort := int(public), int(local)
		if !found || publicErr != nil || localErr != nil || publicPort == 0 || localPort < 1024 ||
			publicPort == publicTURNPort || localPort == turnPort || ports[publicPort] != 0 || localPorts[localPort] {
			return nil, fmt.Errorf("invalid or conflicting -relay-port-map entry %q", pair)
		}
		ports[publicPort] = localPort
		localPorts[localPort] = true
	}
	return ports, nil
}

func (r *managedRelay) password(username string) string {
	mac := hmac.New(sha256.New, []byte(r.secret))
	_, _ = mac.Write([]byte(username))
	return base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
}

func (r *managedRelay) iceServers(s *accountSession) []managedIceServer {
	return r.iceServersFor(s.digest)
}

func (r *managedRelay) stunIceServers() []managedIceServer {
	stun := r.stunURLs
	if len(stun) == 0 {
		stun = []string{"stun:" + r.address}
	}
	return []managedIceServer{{URLs: stun}}
}

func (r *managedRelay) iceServersFor(username string) []managedIceServer {
	servers := r.stunIceServers()
	return append(servers, managedIceServer{
		URLs:       []string{"turn:" + r.address + "?transport=udp", "turn:" + r.address + "?transport=tcp"},
		Username:   username,
		Credential: r.password(username),
	})
}

func (r *managedRelay) grantMachine() ([2]string, error) {
	var users [2]string
	for i := range users {
		token, err := makeToken(32)
		if err != nil {
			return users, err
		}
		users[i] = "machine-" + token
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.grants == nil {
		r.grants = make(map[string]time.Time)
	}
	expiry := time.Now().Add(machineTURNIdle)
	for _, user := range users {
		r.grants[user] = expiry
	}
	return users, nil
}

func (r *managedRelay) revokeMachine(users [2]string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	for _, user := range users {
		delete(r.grants, user)
	}
}

func (r *managedRelay) validMachineGrant(user string) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	now := time.Now()
	if !now.Before(r.grants[user]) {
		return false
	}
	r.grants[user] = now.Add(machineTURNIdle)
	return true
}

var nonPublicRelayNetworks = []netip.Prefix{
	netip.MustParsePrefix("0.0.0.0/8"),
	netip.MustParsePrefix("100.64.0.0/10"),
	netip.MustParsePrefix("192.0.0.0/24"),
	netip.MustParsePrefix("192.0.2.0/24"),
	netip.MustParsePrefix("198.18.0.0/15"),
	netip.MustParsePrefix("198.51.100.0/24"),
	netip.MustParsePrefix("203.0.113.0/24"),
	netip.MustParsePrefix("240.0.0.0/4"),
}

func publicRelayIP(ip netip.Addr) bool {
	if !ip.Is4() || !ip.IsGlobalUnicast() || ip.IsPrivate() {
		return false
	}
	for _, reserved := range nonPublicRelayNetworks {
		if reserved.Contains(ip) {
			return false
		}
	}
	return true
}

func startManagedRelay(m *managedService, config managedRelayConfig, local bool) (*managedRelay, error) {
	bind, advertise := config.bind, config.advertise
	if !bind.Is4() || !advertise.Is4() || (local && (bind != advertise || (!bind.IsLoopback() && !bind.IsPrivate()))) ||
		(!local && !publicRelayIP(advertise)) {
		return nil, errors.New("TURN requires a public -turn-ip, or matching local IPv4 addresses in test mode")
	}
	publicPort := config.publicPort
	if publicPort == 0 {
		publicPort = config.port
	}
	if config.port < 1 || config.port > 65535 || publicPort < 1 || publicPort > 65535 {
		return nil, errors.New("invalid TURN listening or public port")
	}
	newGenerator := func() turn.RelayAddressGenerator {
		return &turn.RelayAddressGeneratorPortRange{
			RelayAddress: advertise.AsSlice(), Address: bind.String(),
			MinPort: uint16(config.minPort), MaxPort: uint16(config.maxPort),
		}
	}
	relayPorts := fmt.Sprintf("UDP relay ports %d-%d", config.minPort, config.maxPort)
	if config.portMap != "" {
		ports, err := parseRelayPortMap(config.portMap, config.port, publicPort)
		if err != nil {
			return nil, err
		}
		newGenerator = func() turn.RelayAddressGenerator {
			return &mappedRelay{bind: bind, advertise: advertise, ports: ports}
		}
		relayPorts = fmt.Sprintf("%d mapped UDP relay ports", len(ports))
	} else if config.minPort < 1024 || config.maxPort > 65535 || config.minPort > config.maxPort ||
		(config.port >= config.minPort && config.port <= config.maxPort) ||
		(publicPort >= config.minPort && publicPort <= config.maxPort) {
		return nil, errors.New("invalid TURN relay port range")
	}

	secret, err := makeToken(32)
	if err != nil {
		return nil, err
	}
	listenAddr := netip.AddrPortFrom(bind, uint16(config.port))
	endpoint := listenAddr.String()
	udp, err := listenTURNPacket("udp4", listenAddr)
	if err != nil {
		return nil, err
	}
	tcp, err := net.Listen("tcp4", endpoint)
	if err != nil {
		_ = udp.Close()
		return nil, err
	}
	r := &managedRelay{address: netip.AddrPortFrom(advertise, uint16(publicPort)).String(), stunURLs: config.stunURLs, secret: secret}
	permit := func(_ net.Addr, address net.IP) bool {
		ip, ok := netip.AddrFromSlice(address)
		if !ok {
			return false
		}
		ip = ip.Unmap()
		if local {
			return ip == advertise
		}
		return publicRelayIP(ip)
	}
	r.server, err = turn.NewServer(turn.ServerConfig{
		Realm: turnRealm,
		AuthHandler: func(username, realm string, _ net.Addr) ([]byte, bool) {
			if realm != turnRealm ||
				(!r.validMachineGrant(username) && (!m.localAccounts || m.sessionByDigest(username) == nil)) {
				return nil, false
			}
			return turn.GenerateAuthKey(username, realm, r.password(username)), true
		},
		PacketConnConfigs: []turn.PacketConnConfig{
			{PacketConn: udp, RelayAddressGenerator: newGenerator(), PermissionHandler: permit},
		},
		ListenerConfigs: []turn.ListenerConfig{
			{Listener: tcp, RelayAddressGenerator: newGenerator(), PermissionHandler: permit},
		},
	})
	if err != nil {
		_ = udp.Close()
		_ = tcp.Close()
		return nil, err
	}
	log.Printf("STUN/TURN listening on %s UDP+TCP, advertising %s with %s", endpoint, r.address, relayPorts)
	return r, nil
}
