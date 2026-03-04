#!/usr/bin/env python3
import socket
import sys
import os
import time
import struct
import threading

MAGIC        = 0x52554450
HEADER_SIZE  = 20
MAX_PAYLOAD  = 1452
DEFAULT_WND  = 64
RETRANSMIT_S = 0.5
MAX_RETRIES  = 15
HB_INTERVAL  = 5.0
RECV_TIMEOUT = 2.0
WRITE_BUF    = 512 * 1024
ACK_BATCH    = 16

TYPE_SYN      = 0x01
TYPE_SYN_ACK  = 0x02
TYPE_FIN      = 0x03
TYPE_FIN_ACK  = 0x04
TYPE_DATA     = 0x05
TYPE_ACK      = 0x06
TYPE_CMD      = 0x07
TYPE_CMD_RESP = 0x08
TYPE_HB       = 0x09
TYPE_HB_ACK   = 0x0A

FLAG_EOF = 0x01


def make_packet(pkt_type, flags=0, window=DEFAULT_WND, seq=0, ack=0, payload=b''):
    hdr = struct.pack('!IBBHIII', MAGIC, pkt_type, flags, window, seq, ack, len(payload))
    return hdr + payload


def parse_packet(data):
    if len(data) < HEADER_SIZE:
        return None
    magic, ptype, flags, window, seq, ack, plen = struct.unpack_from('!IBBHIII', data)
    if magic != MAGIC:
        return None
    return {'type': ptype, 'flags': flags, 'window': window,
            'seq': seq, 'ack': ack,
            'payload': data[HEADER_SIZE:HEADER_SIZE + plen]}


def set_sock_buffers(sock, size=16 * 1024 * 1024):
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, size)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, size)
    except Exception:
        pass


def format_bitrate(nbytes, elapsed):
    if elapsed <= 0:
        return 'N/A'
    bps = (nbytes * 8) / elapsed
    if bps >= 1e9: return f'{bps/1e9:.2f} Gbps'
    if bps >= 1e6: return f'{bps/1e6:.2f} Mbps'
    if bps >= 1e3: return f'{bps/1e3:.2f} Kbps'
    return f'{bps:.0f} bps'


class UdpClient:
    def __init__(self, host='localhost', port=8080):
        self.host       = host
        self.port       = port
        self.sock       = None
        self._hb_stop   = threading.Event()
        self._hb_thread = None

    def _send(self, data):
        self.sock.sendto(data, (self.host, self.port))

    def _recv(self, timeout=RECV_TIMEOUT):
        self.sock.settimeout(timeout)
        try:
            data, _ = self.sock.recvfrom(65535)
            return parse_packet(data)
        except socket.timeout:
            return None

    def _recv_type(self, expected_type, timeout=RECV_TIMEOUT, retries=MAX_RETRIES):
        deadline = time.time() + timeout * retries
        while time.time() < deadline:
            pkt = self._recv(timeout)
            if pkt and pkt['type'] == expected_type:
                return pkt
        return None

    def connect(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        set_sock_buffers(self.sock)
        print(f'Connecting UDP to {self.host}:{self.port}...')

        syn = make_packet(TYPE_SYN, window=DEFAULT_WND)
        for attempt in range(MAX_RETRIES):
            self._send(syn)
            pkt = self._recv(RECV_TIMEOUT)
            if pkt and pkt['type'] == TYPE_SYN_ACK:
                print(pkt['payload'].decode(errors='replace').rstrip())
                self._start_heartbeat()
                return True
            print(f'  SYN timeout, retry {attempt + 1}/{MAX_RETRIES}')
        raise ConnectionError('Failed to connect (no SYN_ACK)')

    def _start_heartbeat(self):
        self._hb_stop.clear()
        self._hb_thread = threading.Thread(target=self._heartbeat_loop, daemon=True)
        self._hb_thread.start()

    def _heartbeat_loop(self):
        hb_seq = 0
        while not self._hb_stop.wait(HB_INTERVAL):
            try:
                self._send(make_packet(TYPE_HB, seq=hb_seq))
                hb_seq += 1
            except Exception:
                break

    def close(self):
        self._hb_stop.set()
        if self.sock:
            try:
                self._send(make_packet(TYPE_FIN))
                self._recv_type(TYPE_FIN_ACK, timeout=1.0, retries=3)
            except Exception:
                pass
            self.sock.close()
            self.sock = None

    def send_command(self, command):
        pkt = make_packet(TYPE_CMD, payload=command.encode())
        for attempt in range(MAX_RETRIES):
            self._send(pkt)
            resp = self._recv_type(TYPE_CMD_RESP, timeout=RECV_TIMEOUT)
            if resp:
                return resp['payload'].decode(errors='replace')
            print(f'  CMD timeout, retry {attempt + 1}/{MAX_RETRIES}')
        raise TimeoutError(f'No response to command: {command}')

    def upload_file(self, filepath):
        if not os.path.exists(filepath):
            print(f'Error: file not found: {filepath}')
            return

        basename = os.path.basename(filepath)
        filesize = os.path.getsize(filepath)
        print(f'File: {os.path.abspath(filepath)}  ({filesize} bytes)')

        resp = self.send_command(f'UPLOAD {basename} {filesize}')
        print(resp.rstrip())

        offset = 0
        if '200' in resp and 'offset=' in resp:
            try:
                offset = int(resp.split('offset=')[1].split()[0].rstrip('\r\n'))
            except Exception:
                offset = 0

        if '200' not in resp:
            return

        if offset > 0:
            print(f'Resuming upload from offset {offset}')

        start      = time.time()
        sent_bytes = 0
        next_seq   = 0
        send_base  = 0
        send_wnd   = {}

        self.sock.setblocking(False)

        with open(filepath, 'rb') as f:
            if offset > 0:
                f.seek(offset)

            all_queued = False
            completed  = False

            while not completed:
                now = time.time()

                while not all_queued and len(send_wnd) < DEFAULT_WND:
                    chunk = f.read(MAX_PAYLOAD)
                    if not chunk:
                        all_queued = True
                        break
                    eof = (f.tell() >= filesize)
                    flg = FLAG_EOF if eof else 0
                    pkt = make_packet(TYPE_DATA, flags=flg,
                                      seq=next_seq, payload=chunk)
                    try:
                        self._send(pkt)
                    except BlockingIOError:
                        f.seek(f.tell() - len(chunk))
                        break
                    send_wnd[next_seq] = {
                        'data': pkt, 'time': now,
                        'retries': 0, 'size': len(chunk)
                    }
                    next_seq += 1
                    if eof:
                        all_queued = True

                try:
                    while True:
                        raw, _ = self.sock.recvfrom(65535)
                        parsed = parse_packet(raw)
                        if not parsed:
                            continue
                        if parsed['type'] == TYPE_ACK:
                            ack_n = parsed['ack']
                            for s in list(send_wnd.keys()):
                                if s < ack_n:
                                    sent_bytes += send_wnd[s]['size']
                                    del send_wnd[s]
                            send_base = ack_n
                        elif parsed['type'] == TYPE_CMD_RESP:
                            if b'226' in parsed['payload']:
                                completed = True
                                break
                except BlockingIOError:
                    pass

                if all_queued and not send_wnd and not completed:
                    time.sleep(0.002)
                    continue

                now = time.time()
                for s, entry in list(send_wnd.items()):
                    if now - entry['time'] > RETRANSMIT_S:
                        if entry['retries'] >= MAX_RETRIES:
                            print(f'\nMax retries at seq {s}')
                            self.sock.setblocking(True)
                            return
                        try:
                            self._send(entry['data'])
                        except BlockingIOError:
                            pass
                        entry['time'] = now
                        entry['retries'] += 1

        self.sock.setblocking(True)
        elapsed = time.time() - start
        total   = sent_bytes + offset
        print(f'\nUpload complete!')
        print(f'  Size:  {total} bytes')
        print(f'  Time:  {elapsed:.2f} s')
        print(f'  Speed: {format_bitrate(sent_bytes, elapsed)}')

    def download_file(self, filename, save_as=None):
        if save_as is None:
            save_as = filename

        resp = self.send_command(f'DOWNLOAD {filename}')
        print(resp.rstrip())

        if '200' not in resp:
            return

        file_size = 0
        offset    = 0
        try:
            file_size = int(resp.split('filesize=')[1].split()[0])
            if 'offset=' in resp:
                offset = int(resp.split('offset=')[1].split()[0].rstrip('\r\n'))
        except Exception:
            pass

        print(f'Receiving {filename} ({file_size} bytes)...')

        expected_seq = 0
        recv_buffer  = {}
        received     = 0
        write_buf    = bytearray()
        ack_counter  = 0
        start        = time.time()
        done         = False

        with open(save_as, 'ab' if offset > 0 else 'wb') as f:
            while not done:
                self.sock.settimeout(RECV_TIMEOUT)
                try:
                    raw, _ = self.sock.recvfrom(65535)
                except socket.timeout:
                    print('\nReceive timeout — connection may be lost')
                    break

                pkt = parse_packet(raw)
                if not pkt:
                    continue

                if pkt['type'] == TYPE_DATA:
                    seq    = pkt['seq']
                    is_eof = bool(pkt['flags'] & FLAG_EOF)

                    if seq == expected_seq:
                        write_buf.extend(pkt['payload'])
                        received     += len(pkt['payload'])
                        expected_seq += 1
                        ack_counter  += 1

                        while expected_seq in recv_buffer:
                            d = recv_buffer.pop(expected_seq)
                            write_buf.extend(d)
                            received     += len(d)
                            expected_seq += 1
                            ack_counter  += 1

                        has_gap = bool(recv_buffer)

                        # Mirror server delayed ACK: send every ACK_BATCH packets
                        # or immediately when there's a gap or EOF
                        if is_eof or has_gap or ack_counter >= ACK_BATCH:
                            ack_pkt = make_packet(TYPE_ACK, ack=expected_seq,
                                                  window=DEFAULT_WND)
                            self._send(ack_pkt)
                            ack_counter = 0

                        if len(write_buf) >= WRITE_BUF:
                            f.write(write_buf)
                            write_buf.clear()

                        if file_size > 0:
                            pct = (offset + received) / file_size * 100
                            print(f'  {offset+received}/{file_size} bytes '
                                  f'({pct:.1f}%)\r', end='', flush=True)

                        if is_eof:
                            done = True

                    elif seq > expected_seq:
                        recv_buffer[seq] = pkt['payload']
                        ack_pkt = make_packet(TYPE_ACK, ack=expected_seq,
                                              window=DEFAULT_WND)
                        self._send(ack_pkt)
                        ack_counter = 0
                    else:
                        ack_pkt = make_packet(TYPE_ACK, ack=expected_seq,
                                              window=DEFAULT_WND)
                        self._send(ack_pkt)

                elif pkt['type'] == TYPE_CMD_RESP:
                    msg = pkt['payload'].decode(errors='replace')
                    if '226' in msg:
                        print(f'\n{msg.rstrip()}')
                        done = True

            if write_buf:
                f.write(write_buf)

        elapsed = time.time() - start
        print(f'\nDownload complete!')
        print(f'  File:  {save_as}')
        print(f'  Size:  {received} bytes')
        print(f'  Time:  {elapsed:.2f} s')
        print(f'  Speed: {format_bitrate(received, elapsed)}')

    def interactive(self):
        print('\n=== Interactive Mode (UDP) ===')
        print('Commands: ECHO <msg>, TIME, UPLOAD <file>, DOWNLOAD <file>, CLOSE/QUIT')
        print('')
        while True:
            try:
                cmd = input('> ').strip()
                if not cmd:
                    continue
                parts = cmd.split()
                verb  = parts[0].upper() if parts else ''
                if verb in ('QUIT', 'EXIT', 'CLOSE'):
                    print(self.send_command('CLOSE').rstrip())
                    break
                elif verb == 'UPLOAD' and len(parts) >= 2:
                    self.upload_file(parts[1])
                elif verb == 'DOWNLOAD' and len(parts) >= 2:
                    save_as = parts[2] if len(parts) >= 3 else None
                    self.download_file(parts[1], save_as)
                else:
                    print(self.send_command(cmd).rstrip())
            except KeyboardInterrupt:
                print('\nClosing...')
                break
            except Exception as e:
                print(f'Error: {e}')
                break


class TcpClient:
    def __init__(self, host='localhost', port=8080):
        self.host = host
        self.port = port
        self.sock = None

    def connect(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        print(f'Connecting TCP to {self.host}:{self.port}...')
        self.sock.connect((self.host, self.port))
        print(self.sock.recv(1024).decode(errors='replace'), end='')

    def send_command(self, command):
        self.sock.sendall((command + '\n').encode())

    def recv_response(self):
        return self.sock.recv(4096).decode(errors='replace')

    def _recv_line(self, timeout=10.0):
        self.sock.settimeout(timeout)
        buf = b''
        while True:
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                break
            buf += chunk
            if b'\n' in buf:
                break
        nl = buf.find(b'\n')
        if nl >= 0:
            return buf[:nl + 1], buf[nl + 1:]
        return buf, b''

    def upload_file(self, filename):
        if not os.path.exists(filename):
            print(f'Error: file not found: {filename}')
            return

        filesize = os.path.getsize(filename)
        basename = os.path.basename(filename)
        print(f'File: {os.path.abspath(filename)}  ({filesize} bytes)')

        self.send_command(f'UPLOAD {basename} {filesize}')
        resp_bytes, _ = self._recv_line(timeout=5.0)
        print(resp_bytes.decode(errors='replace'), end='')

        if b'200' not in resp_bytes:
            return

        offset = 0
        resp_str = resp_bytes.decode(errors='replace')
        try:
            import re
            m = re.search(r'from offset\s+(\d+)', resp_str)
            if m:
                offset = int(m.group(1))
        except Exception:
            offset = 0

        if offset > 0:
            print(f'Resuming upload from offset {offset}')

        start = time.time()
        sent  = 0
        with open(filename, 'rb') as f:
            if offset > 0:
                f.seek(offset)
            while True:
                chunk = f.read(65536)
                if not chunk:
                    break
                self.sock.sendall(chunk)
                sent += len(chunk)

        self.sock.settimeout(120.0)
        final = b''
        while b'226' not in final:
            data = self.sock.recv(4096)
            if not data:
                break
            final += data
        elapsed = time.time() - start

        print(final.decode(errors='replace').strip())
        print(f'\nUpload complete!')
        print(f'  Sent:  {sent} bytes (offset {offset})')
        print(f'  Time:  {elapsed:.2f} s')
        print(f'  Speed: {format_bitrate(sent, elapsed)}')

    def download_file(self, filename, save_as=None, explicit_offset=None):
        if save_as is None:
            save_as = filename

        if explicit_offset is not None:
            local_offset = explicit_offset
            if local_offset > 0:
                print(f'Manual resume offset: {local_offset}')
        elif os.path.exists(save_as):
            local_offset = os.path.getsize(save_as)
            if local_offset > 0:
                print(f'Local file exists: {save_as} ({local_offset} bytes) — attempting resume')
        else:
            local_offset = 0

        cmd = f'DOWNLOAD {filename}' if local_offset == 0 else f'DOWNLOAD {filename} {local_offset}'
        self.send_command(cmd)

        header, leftover = self._recv_line(timeout=10.0)
        print(header.decode(errors='replace'), end='')

        if b'200' not in header:
            return

        file_size = 0
        try:
            import re
            m = re.search(r'size\s*=?\s*(\d+)', header.decode(errors='replace'))
            if m:
                file_size = int(m.group(1))
        except Exception:
            pass

        start    = time.time()
        received = 0

        open_mode = 'ab' if local_offset > 0 else 'wb'
        with open(save_as, open_mode) as f:
            pending = leftover
            self.sock.settimeout(60.0)
            while True:
                if pending:
                    data   = pending
                    pending = b''
                else:
                    data = self.sock.recv(65536)
                    if not data:
                        break
                if b'\r\n226' in data:
                    idx = data.index(b'\r\n226')
                    if idx > 0:
                        f.write(data[:idx])
                        received += idx
                    print('\r\n226' + data[idx + 5:].decode(errors='replace'))
                    break
                f.write(data)
                received += len(data)
                if file_size > 0:
                    total = local_offset + received
                    pct   = total / file_size * 100
                    print(f'  {total}/{file_size} bytes ({pct:.1f}%)\r', end='', flush=True)

        elapsed = time.time() - start
        print(f'\nDownload complete!')
        print(f'  File:  {save_as}')
        print(f'  Recv:  {received} bytes (offset {local_offset})')
        print(f'  Time:  {elapsed:.2f} s')
        print(f'  Speed: {format_bitrate(received, elapsed)}')

    def interactive(self):
        print('\n=== Interactive Mode (TCP) ===')
        print('Commands: ECHO <msg>, TIME, UPLOAD <file>, DOWNLOAD <file> [offset], CLOSE')
        print('')
        while True:
            try:
                cmd = input('> ').strip()
                if not cmd:
                    continue

                parts = cmd.split()
                verb  = parts[0].upper() if parts else ''

                if verb in ('QUIT', 'EXIT', 'CLOSE'):
                    self.send_command('CLOSE')
                    try:
                        print(self.sock.recv(4096).decode(errors='replace'), end='')
                    except Exception:
                        pass
                    break
                elif verb == 'UPLOAD' and len(parts) >= 2:
                    self.upload_file(parts[1])
                elif verb == 'DOWNLOAD' and len(parts) >= 2:
                    explicit_offset = None
                    save_as         = None
                    if len(parts) >= 3:
                        try:
                            explicit_offset = int(parts[2])
                        except ValueError:
                            save_as = parts[2]
                    self.download_file(parts[1], save_as, explicit_offset)
                else:
                    self.send_command(cmd)
                    try:
                        print(self.sock.recv(4096).decode(errors='replace'), end='')
                    except Exception as e:
                        print(f'Error reading response: {e}')
                        break
            except KeyboardInterrupt:
                print('\nClosing...')
                break
            except Exception as e:
                print(f'Error: {e}')
                break

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except Exception:
                pass


def print_usage():
    print('TCP/UDP Client')
    print('Usage:  python client_improved.py [options] <mode> [args]')
    print('Options:')
    print('  -h, --host <host>   Server host (default: localhost)')
    print('  -p, --port <port>   Server port (default: 8080)')
    print('  -u, --udp           Use UDP (default: TCP)')
    print('Modes:')
    print('  interactive')
    print('  upload   <filepath>')
    print('  download <filename> [save_as]')


def main():
    host    = 'localhost'
    port    = 8080
    use_udp = False
    args    = sys.argv[1:]

    i = 0
    while i < len(args):
        if args[i] in ('-h', '--host') and i + 1 < len(args):
            host = args[i + 1]; args.pop(i); args.pop(i)
        elif args[i] in ('-p', '--port') and i + 1 < len(args):
            port = int(args[i + 1]); args.pop(i); args.pop(i)
        elif args[i] in ('-u', '--udp'):
            use_udp = True; args.pop(i)
        else:
            i += 1

    if not args:
        print_usage()
        sys.exit(1)

    print(f'Protocol: {"UDP" if use_udp else "TCP"}')
    client = UdpClient(host, port) if use_udp else TcpClient(host, port)

    try:
        client.connect()
        command = args[0].lower()
        if command == 'interactive':
            client.interactive()
        elif command == 'upload':
            if len(args) < 2:
                print('Error: specify file to upload'); sys.exit(1)
            client.upload_file(args[1])
        elif command == 'download':
            if len(args) < 2:
                print('Error: specify file to download'); sys.exit(1)
            client.download_file(args[1], args[2] if len(args) > 2 else None)
        else:
            print(f'Unknown mode: {command}'); print_usage()
    except KeyboardInterrupt:
        print('\nInterrupted')
    except Exception as e:
        print(f'Error: {e}'); sys.exit(1)
    finally:
        client.close()


if __name__ == '__main__':
    main()
