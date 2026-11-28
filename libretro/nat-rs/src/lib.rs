//! Small frame-in/frame-out IPv4 NAT for the HLE Nintendo DS access point.
//!
//! This is intentionally a narrow user-mode gateway: ARP, DHCP, DNS forwarding,
//! ICMP echo, UDP, and a small TCP proxy. It uses only Rust's standard library
//! and never blocks the emulation thread waiting for a network response.

use std::collections::VecDeque;
use std::io::{Read, Write};
use std::net::{Ipv4Addr, SocketAddrV4, TcpStream, UdpSocket};
use std::sync::mpsc::{self, Receiver, SyncSender, TryRecvError};
use std::thread;
use std::time::Duration;

const MTU: usize = 1500;
const QUEUE_MAX: usize = 32;
const GATEWAY_MAC: [u8; 6] = [0x00, 0xf0, 0x77, 0x77, 0x77, 0x77];
const GATEWAY: Ipv4Addr = Ipv4Addr::new(10, 64, 0, 1);
const LEASE: Ipv4Addr = Ipv4Addr::new(10, 64, 0, 16);
const DNS: Ipv4Addr = Ipv4Addr::new(10, 64, 0, 2);

struct UdpFlow {
    guest_ip: Ipv4Addr,
    guest_port: u16,
    remote_ip: Ipv4Addr,
    remote_port: u16,
    guest_mac: [u8; 6],
    socket: UdpSocket,
}

enum TcpCommand {
    Send(Vec<u8>),
    Close,
}
enum TcpEvent {
    Connected(u64),
    Data(u64, Vec<u8>),
    Closed(u64),
}
struct TcpFlow {
    id: u64,
    guest_ip: Ipv4Addr,
    guest_port: u16,
    remote_ip: Ipv4Addr,
    remote_port: u16,
    guest_mac: [u8; 6],
    guest_next: u32,
    host_next: u32,
    established: bool,
    connected: bool,
    fin_sent: bool,
    command: SyncSender<TcpCommand>,
}

struct Nat {
    output: VecDeque<Vec<u8>>,
    udp: Vec<UdpFlow>,
    resolver: Ipv4Addr,
    guest_mac: [u8; 6],
    tcp: Vec<TcpFlow>,
    tcp_tx: SyncSender<TcpEvent>,
    tcp_rx: Receiver<TcpEvent>,
    next_tcp_id: u64,
}

impl Nat {
    fn new() -> Self {
        let resolver = std::fs::read_to_string("/etc/resolv.conf")
            .ok()
            .and_then(|text| {
                text.lines().find_map(|line| {
                    let mut words = line.split_whitespace();
                    (words.next() == Some("nameserver"))
                        .then(|| words.next()?.parse().ok())
                        .flatten()
                })
            })
            .unwrap_or(Ipv4Addr::new(1, 1, 1, 1));
        let (tcp_tx, tcp_rx) = mpsc::sync_channel(64);
        Self {
            output: VecDeque::with_capacity(QUEUE_MAX),
            udp: Vec::new(),
            resolver,
            guest_mac: [0; 6],
            tcp: Vec::new(),
            tcp_tx,
            tcp_rx,
            next_tcp_id: 1,
        }
    }

    fn push(&mut self, frame: Vec<u8>) {
        if self.output.len() == QUEUE_MAX {
            self.output.pop_front();
        }
        self.output.push_back(frame);
    }

    fn input(&mut self, frame: &[u8]) {
        if frame.len() < 14 {
            return;
        }
        if frame[6] & 1 == 0 {
            self.guest_mac.copy_from_slice(&frame[6..12]);
        }
        match be16(frame, 12) {
            Some(0x0806) => self.arp(frame),
            Some(0x0800) => self.ipv4(frame),
            _ => {}
        }
    }

    fn arp(&mut self, f: &[u8]) {
        if f.len() < 42
            || be16(f, 20) != Some(1)
            || be16(f, 22) != Some(0x0800)
            || f[18] != 6
            || f[19] != 4
            || be16(f, 24) != Some(1)
        {
            return;
        }
        let target = ipv4(f, 38);
        if target != GATEWAY && target != DNS {
            return;
        }
        let mut out = vec![0u8; 42];
        out[..6].copy_from_slice(&f[22..28]);
        out[6..12].copy_from_slice(&GATEWAY_MAC);
        put16(&mut out, 12, 0x0806);
        put16(&mut out, 14, 1);
        put16(&mut out, 16, 0x0800);
        out[18] = 6;
        out[19] = 4;
        put16(&mut out, 20, 2);
        out[22..28].copy_from_slice(&GATEWAY_MAC);
        out[28..32].copy_from_slice(&target.octets());
        out[32..38].copy_from_slice(&f[22..28]);
        out[38..42].copy_from_slice(&f[28..32]);
        self.push(out);
    }

    fn ipv4(&mut self, f: &[u8]) {
        if f.len() < 34 || f[14] >> 4 != 4 {
            return;
        }
        let ihl = ((f[14] & 15) as usize) * 4;
        let total = be16(f, 16).unwrap_or(0) as usize;
        if ihl < 20 || total < ihl || f.len() < 14 + total {
            return;
        }
        let src = ipv4(f, 26);
        let dst = ipv4(f, 30);
        let p = 14 + ihl;
        match f[23] {
            6 => self.tcp_input(f, p, total - ihl, src, dst),
            17 => self.udp_input(f, p, total - ihl, src, dst),
            1 if dst == GATEWAY && total >= ihl + 8 && f[p] == 8 => {
                self.icmp(f, p, total - ihl, src)
            }
            _ => {}
        }
    }

    fn udp_input(&mut self, f: &[u8], p: usize, ip_len: usize, src: Ipv4Addr, dst: Ipv4Addr) {
        if ip_len < 8 {
            return;
        }
        let source_port = be16(f, p).unwrap_or(0);
        let dest_port = be16(f, p + 2).unwrap_or(0);
        let len = be16(f, p + 4).unwrap_or(0) as usize;
        if len < 8 || len > ip_len {
            return;
        }
        let payload = &f[p + 8..p + len];
        if source_port == 68 && dest_port == 67 {
            self.dhcp(f, payload);
            return;
        }
        let remote = if dst == DNS && dest_port == 53 {
            self.resolver
        } else {
            dst
        };
        let i = match self.udp.iter().position(|x| {
            x.guest_ip == src
                && x.guest_port == source_port
                && x.remote_ip == remote
                && x.remote_port == dest_port
        }) {
            Some(i) => i,
            None => {
                if self.udp.len() >= 64 {
                    self.udp.remove(0);
                }
                let Ok(sock) = UdpSocket::bind(SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, 0)) else {
                    return;
                };
                if sock.connect(SocketAddrV4::new(remote, dest_port)).is_err() {
                    return;
                }
                if sock.set_nonblocking(true).is_err() {
                    return;
                }
                self.udp.push(UdpFlow {
                    guest_ip: src,
                    guest_port: source_port,
                    remote_ip: remote,
                    remote_port: dest_port,
                    guest_mac: self.guest_mac,
                    socket: sock,
                });
                self.udp.len() - 1
            }
        };
        let flow = &self.udp[i];
        let _ = flow.socket.send(payload);
        self.poll_udp();
    }

    fn dhcp(&mut self, frame: &[u8], request: &[u8]) {
        if request.len() < 240 || request[236..240] != [99, 130, 83, 99] {
            return;
        }
        let mut message_type = 1u8;
        let mut cursor = 240;
        while cursor < request.len() {
            let option = request[cursor];
            cursor += 1;
            if option == 255 {
                break;
            }
            if option == 0 {
                continue;
            }
            let Some(&length) = request.get(cursor) else {
                break;
            };
            cursor += 1;
            let end = cursor.saturating_add(length as usize);
            if end > request.len() {
                break;
            }
            if option == 53 && length == 1 {
                message_type = request[cursor];
            }
            cursor = end;
        }
        if message_type != 1 && message_type != 3 {
            return;
        }
        let mut reply = vec![0u8; 240];
        reply[0] = 2;
        reply[1] = 1;
        reply[2] = 6;
        reply[4..8].copy_from_slice(&request[4..8]);
        reply[10..12].copy_from_slice(&request[10..12]);
        reply[12..16].copy_from_slice(&LEASE.octets());
        reply[16..20].copy_from_slice(&GATEWAY.octets());
        reply[28..44].copy_from_slice(&request[28..44]);
        reply[236..240].copy_from_slice(&[99, 130, 83, 99]);
        reply.extend_from_slice(&[53, 1, if message_type == 1 { 2 } else { 5 }]);
        reply.extend_from_slice(&[54, 4, 10, 64, 0, 1]);
        reply.extend_from_slice(&[51, 4, 0, 1, 0x51, 0x80]);
        reply.extend_from_slice(&[1, 4, 255, 255, 255, 0]);
        reply.extend_from_slice(&[3, 4, 10, 64, 0, 1]);
        reply.extend_from_slice(&[6, 4, 10, 64, 0, 2]);
        reply.push(255);
        let mut udp = vec![0u8; 8];
        put16(&mut udp, 0, 67);
        put16(&mut udp, 2, 68);
        let udp_len = 8 + reply.len();
        put16(&mut udp, 4, udp_len as u16);
        udp.extend_from_slice(&reply);
        if let Some(mut out) = ip_frame(GATEWAY, Ipv4Addr::BROADCAST, 17, &udp, self.guest_mac) {
            if frame.len() >= 12 {
                out[..6].copy_from_slice(&frame[6..12]);
                out[6..12].copy_from_slice(&GATEWAY_MAC);
            }
            self.push(out);
        }
    }

    fn poll_udp(&mut self) {
        let mut i = 0;
        while i < self.udp.len() {
            let flow = &self.udp[i];
            let mut buf = [0u8; 1472];
            match flow.socket.recv_from(&mut buf) {
                Ok((n, _)) => {
                    let src = if flow.remote_port == 53 && flow.remote_ip == self.resolver {
                        DNS
                    } else {
                        flow.remote_ip
                    };
                    if let Some(frame) = udp_frame(
                        flow.guest_ip,
                        flow.guest_port,
                        src,
                        flow.remote_port,
                        &buf[..n],
                        flow.guest_mac,
                    ) {
                        self.push(frame);
                    }
                }
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {}
                Err(_) => {
                    self.udp.remove(i);
                    continue;
                }
            }
            i += 1;
        }
    }

    fn icmp(&mut self, f: &[u8], p: usize, len: usize, src: Ipv4Addr) {
        let mut body = f[p..p + len].to_vec();
        body[0] = 0;
        body[2..4].fill(0);
        let sum = checksum(&body);
        put16(&mut body, 2, sum);
        if let Some(frame) = ip_frame(src, GATEWAY, 1, &body, self.guest_mac) {
            self.push(frame);
        }
    }

    fn tcp_input(&mut self, f: &[u8], p: usize, ip_len: usize, src: Ipv4Addr, dst: Ipv4Addr) {
        if ip_len < 20 {
            return;
        }
        let src_port = be16(f, p).unwrap_or(0);
        let dst_port = be16(f, p + 2).unwrap_or(0);
        let seq = be32(f, p + 4).unwrap_or(0);
        let flags = f[p + 13];
        let offset = ((f[p + 12] >> 4) as usize) * 4;
        if offset < 20 || offset > ip_len {
            return;
        }
        let payload = &f[p + offset..p + ip_len];
        let at = self.tcp.iter().position(|x| {
            x.guest_ip == src
                && x.guest_port == src_port
                && x.remote_ip == dst
                && x.remote_port == dst_port
        });
        if flags & 0x02 != 0 && at.is_none() {
            if self.tcp.len() >= 32 {
                self.tcp.remove(0);
            }
            let id = self.next_tcp_id;
            self.next_tcp_id = self.next_tcp_id.wrapping_add(1).max(1);
            let initial = (id as u32).wrapping_mul(0x9e37_79b9);
            let (tx, rx) = mpsc::sync_channel(32);
            let events = self.tcp_tx.clone();
            thread::spawn(move || tcp_worker(id, dst, dst_port, rx, events));
            self.tcp.push(TcpFlow {
                id,
                guest_ip: src,
                guest_port: src_port,
                remote_ip: dst,
                remote_port: dst_port,
                guest_mac: self.guest_mac,
                guest_next: seq.wrapping_add(1),
                host_next: initial,
                established: false,
                connected: false,
                fin_sent: false,
                command: tx,
            });
            return;
        }
        let Some(index) = at else {
            return;
        };
        if flags & 0x10 != 0
            && self.tcp[index].fin_sent
            && be32(f, p + 8).unwrap_or(0) == self.tcp[index].host_next
        {
            self.tcp.remove(index);
            return;
        }
        let mut reply = None;
        {
            let flow = &mut self.tcp[index];
            if flags & 0x10 != 0 && !flow.established && flow.connected {
                flow.established = true;
            }
            if !payload.is_empty() && seq == flow.guest_next {
                flow.guest_next = flow.guest_next.wrapping_add(payload.len() as u32);
                let _ = flow.command.send(TcpCommand::Send(payload.to_vec()));
                reply = tcp_frame(flow, flow.host_next, 0x10, &[]);
            }
            if flags & 0x01 != 0 && seq.wrapping_add(payload.len() as u32) == flow.guest_next {
                flow.guest_next = flow.guest_next.wrapping_add(1);
                let _ = flow.command.send(TcpCommand::Close);
                reply = tcp_frame(flow, flow.host_next, 0x10, &[]);
            }
        }
        if let Some(frame) = reply {
            self.push(frame);
        }
    }

    fn poll(&mut self) {
        self.poll_udp();
        while let Ok(event) = self.tcp_rx.try_recv() {
            match event {
                TcpEvent::Connected(id) => {
                    let frame = if let Some(flow) = self.tcp.iter_mut().find(|x| x.id == id) {
                        let frame = tcp_frame(flow, flow.host_next, 0x12, &[]);
                        flow.host_next = flow.host_next.wrapping_add(1);
                        flow.connected = true;
                        frame
                    } else {
                        None
                    };
                    if let Some(frame) = frame {
                        self.push(frame);
                    }
                }
                TcpEvent::Data(id, data) => {
                    let frame = if let Some(flow) = self.tcp.iter_mut().find(|x| x.id == id) {
                        let frame = tcp_frame(flow, flow.host_next, 0x18, &data);
                        flow.host_next = flow.host_next.wrapping_add(data.len() as u32);
                        frame
                    } else {
                        None
                    };
                    if let Some(frame) = frame {
                        self.push(frame);
                    }
                }
                TcpEvent::Closed(id) => {
                    let index = self.tcp.iter().position(|x| x.id == id);
                    let mut remove = false;
                    let frame = if let Some(index) = index {
                        let flow = &mut self.tcp[index];
                        if flow.connected {
                            flow.fin_sent = true;
                            let frame = tcp_frame(flow, flow.host_next, 0x11, &[]);
                            flow.host_next = flow.host_next.wrapping_add(1);
                            frame
                        } else {
                            remove = true;
                            None
                        }
                    } else {
                        None
                    };
                    if remove {
                        if let Some(i) = index {
                            self.tcp.remove(i);
                        }
                    }
                    if let Some(frame) = frame {
                        self.push(frame);
                    }
                }
            }
        }
    }
}

fn tcp_worker(
    id: u64,
    address: Ipv4Addr,
    port: u16,
    commands: Receiver<TcpCommand>,
    events: SyncSender<TcpEvent>,
) {
    let Ok(mut stream) = TcpStream::connect_timeout(
        &SocketAddrV4::new(address, port).into(),
        Duration::from_secs(5),
    ) else {
        let _ = events.send(TcpEvent::Closed(id));
        return;
    };
    if stream.set_nonblocking(true).is_err() {
        let _ = events.send(TcpEvent::Closed(id));
        return;
    }
    if events.send(TcpEvent::Connected(id)).is_err() {
        return;
    }
    let mut pending = VecDeque::<Vec<u8>>::new();
    let mut incoming = [0u8; 1200];
    let mut close_requested = false;
    loop {
        loop {
            let command = match commands.try_recv() {
                Ok(command) => command,
                Err(TryRecvError::Empty) => break,
                Err(TryRecvError::Disconnected) => {
                    let _ = events.send(TcpEvent::Closed(id));
                    return;
                }
            };
            match command {
                TcpCommand::Send(bytes) => pending.push_back(bytes),
                TcpCommand::Close => close_requested = true,
            }
        }
        if let Some(front) = pending.front_mut() {
            match stream.write(front) {
                Ok(0) => {
                    let _ = events.send(TcpEvent::Closed(id));
                    return;
                }
                Ok(n) => {
                    front.drain(..n);
                    if front.is_empty() {
                        pending.pop_front();
                    }
                }
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {}
                Err(_) => {
                    let _ = events.send(TcpEvent::Closed(id));
                    return;
                }
            }
        }
        if close_requested && pending.is_empty() {
            let _ = stream.shutdown(std::net::Shutdown::Write);
            close_requested = false;
        }
        match stream.read(&mut incoming) {
            Ok(0) => {
                let _ = events.send(TcpEvent::Closed(id));
                return;
            }
            Ok(n) => {
                if events
                    .send(TcpEvent::Data(id, incoming[..n].to_vec()))
                    .is_err()
                {
                    return;
                }
            }
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {}
            Err(_) => {
                let _ = events.send(TcpEvent::Closed(id));
                return;
            }
        }
        thread::sleep(Duration::from_millis(2));
    }
}

fn udp_frame(
    src: Ipv4Addr,
    sport: u16,
    dst: Ipv4Addr,
    dport: u16,
    payload: &[u8],
    guest_mac: [u8; 6],
) -> Option<Vec<u8>> {
    if payload.len() + 8 > 1472 {
        return None;
    }
    let mut udp = vec![0u8; 8 + payload.len()];
    let udp_len = udp.len() as u16;
    put16(&mut udp, 0, sport);
    put16(&mut udp, 2, dport);
    put16(&mut udp, 4, udp_len);
    udp[8..].copy_from_slice(payload);
    let mut pseudo = Vec::with_capacity(12 + udp.len());
    pseudo.extend_from_slice(&src.octets());
    pseudo.extend_from_slice(&dst.octets());
    pseudo.extend_from_slice(&[0, 17]);
    pseudo.extend_from_slice(&(udp.len() as u16).to_be_bytes());
    pseudo.extend_from_slice(&udp);
    let c = checksum(&pseudo);
    put16(&mut udp, 6, if c == 0 { 0xffff } else { c });
    ip_frame(src, dst, 17, &udp, guest_mac)
}

fn tcp_frame(flow: &TcpFlow, seq: u32, flags: u8, payload: &[u8]) -> Option<Vec<u8>> {
    if payload.len() + 20 > 1460 {
        return None;
    }
    let mut tcp = vec![0u8; 20 + payload.len()];
    put16(&mut tcp, 0, flow.remote_port);
    put16(&mut tcp, 2, flow.guest_port);
    tcp[4..8].copy_from_slice(&seq.to_be_bytes());
    tcp[8..12].copy_from_slice(&flow.guest_next.to_be_bytes());
    tcp[12] = 0x50;
    tcp[13] = flags;
    put16(&mut tcp, 14, 65535);
    tcp[20..].copy_from_slice(payload);
    let mut pseudo = Vec::with_capacity(12 + tcp.len());
    pseudo.extend_from_slice(&flow.remote_ip.octets());
    pseudo.extend_from_slice(&flow.guest_ip.octets());
    pseudo.extend_from_slice(&[0, 6]);
    pseudo.extend_from_slice(&(tcp.len() as u16).to_be_bytes());
    pseudo.extend_from_slice(&tcp);
    put16(&mut tcp, 16, checksum(&pseudo));
    ip_frame(flow.remote_ip, flow.guest_ip, 6, &tcp, flow.guest_mac)
}

fn ip_frame(
    src: Ipv4Addr,
    dst: Ipv4Addr,
    proto: u8,
    payload: &[u8],
    guest_mac: [u8; 6],
) -> Option<Vec<u8>> {
    if payload.len() + 20 > MTU {
        return None;
    }
    let mut out = vec![0u8; 14 + 20 + payload.len()];
    out[..6].copy_from_slice(&guest_mac);
    out[6..12].copy_from_slice(&GATEWAY_MAC);
    put16(&mut out, 12, 0x0800);
    let i = 14;
    out[i] = 0x45;
    put16(&mut out, i + 2, (20 + payload.len()) as u16);
    put16(&mut out, i + 6, 0x4000);
    out[i + 8] = 64;
    out[i + 9] = proto;
    out[i + 12..i + 16].copy_from_slice(&src.octets());
    out[i + 16..i + 20].copy_from_slice(&dst.octets());
    let c = checksum(&out[i..i + 20]);
    put16(&mut out, i + 10, c);
    out[i + 20..].copy_from_slice(payload);
    Some(out)
}

fn checksum(bytes: &[u8]) -> u16 {
    let mut sum = 0u32;
    let mut chunks = bytes.chunks_exact(2);
    for c in &mut chunks {
        sum += u16::from_be_bytes([c[0], c[1]]) as u32;
    }
    if let Some(&b) = chunks.remainder().first() {
        sum += (b as u32) << 8;
    }
    while sum >> 16 != 0 {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    !(sum as u16)
}
fn be16(b: &[u8], o: usize) -> Option<u16> {
    Some(u16::from_be_bytes([*b.get(o)?, *b.get(o + 1)?]))
}
fn be32(b: &[u8], o: usize) -> Option<u32> {
    Some(u32::from_be_bytes([
        *b.get(o)?,
        *b.get(o + 1)?,
        *b.get(o + 2)?,
        *b.get(o + 3)?,
    ]))
}
fn put16(b: &mut [u8], o: usize, v: u16) {
    b[o..o + 2].copy_from_slice(&v.to_be_bytes());
}
fn ipv4(b: &[u8], o: usize) -> Ipv4Addr {
    Ipv4Addr::new(b[o], b[o + 1], b[o + 2], b[o + 3])
}

#[no_mangle]
pub extern "C" fn seedless_nat_new() -> *mut std::ffi::c_void {
    Box::into_raw(Box::new(Nat::new())).cast()
}

#[no_mangle]
pub unsafe extern "C" fn seedless_nat_free(ctx: *mut std::ffi::c_void) {
    if !ctx.is_null() {
        drop(Box::from_raw(ctx.cast::<Nat>()));
    }
}

#[no_mangle]
pub unsafe extern "C" fn seedless_nat_input(
    ctx: *mut std::ffi::c_void,
    data: *const u8,
    len: usize,
) -> i32 {
    if ctx.is_null() || data.is_null() || len > MTU + 18 {
        return -1;
    }
    let nat = &mut *ctx.cast::<Nat>();
    nat.input(std::slice::from_raw_parts(data, len));
    len as i32
}

#[no_mangle]
pub unsafe extern "C" fn seedless_nat_receive(
    ctx: *mut std::ffi::c_void,
    out: *mut u8,
    capacity: usize,
) -> i32 {
    if ctx.is_null() || out.is_null() {
        return 0;
    }
    let nat = &mut *ctx.cast::<Nat>();
    nat.poll();
    let Some(frame) = nat.output.pop_front() else {
        return 0;
    };
    if frame.len() > capacity {
        return -1;
    }
    std::ptr::copy_nonoverlapping(frame.as_ptr(), out, frame.len());
    frame.len() as i32
}
