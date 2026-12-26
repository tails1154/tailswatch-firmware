#!/usr/bin/env python3
"""Bridge TailsWatch+ to Luma Nearby Hand/1.

The watch link is a small length-prefixed JSON/raw-byte protocol on the local LAN.
The bridge terminates that link and speaks Luma Hand/1 with Ed25519 mutual
authentication. This keeps the watch firmware small while preserving Luma's real
protocol and integrity checks. It does not upload files anywhere.
"""

from __future__ import annotations

import hashlib
import hmac
import json
import os
from pathlib import Path
import secrets
import socket
import ssl
import struct
import threading
import time
import datetime

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey
from cryptography.x509.oid import NameOID

DISCOVERY_GROUP = "239.255.53.31"
DISCOVERY_PORT = 53531
HAND_PORT = 53532
WATCH_PORT = 53533
MAX_FRAME = 1 << 20
AUTH_CONTEXT = b"luma-hand/1 auth"
CONFIG_DIR = Path.home() / ".config" / "tailswatch-nearby"


def send_frame(sock: socket.socket, value: dict) -> None:
    payload = json.dumps(value, separators=(",", ":")).encode()
    if len(payload) > MAX_FRAME:
        raise ValueError("frame too large")
    sock.sendall(struct.pack(">I", len(payload)) + payload)


def recv_exact(sock: socket.socket, size: int) -> bytes:
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise ConnectionError("peer closed the connection")
        data.extend(chunk)
    return bytes(data)


def recv_frame(sock: socket.socket) -> dict:
    size = struct.unpack(">I", recv_exact(sock, 4))[0]
    if not 0 < size <= MAX_FRAME:
        raise ValueError("invalid frame size")
    value = json.loads(recv_exact(sock, size))
    if not isinstance(value, dict):
        raise ValueError("frame is not an object")
    return value


def peer_id(public_key: Ed25519PublicKey) -> str:
    der = public_key.public_bytes(serialization.Encoding.DER,
                                  serialization.PublicFormat.SubjectPublicKeyInfo)
    return hashlib.sha256(der).hexdigest()


class Identity:
    def __init__(self) -> None:
        CONFIG_DIR.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.key_path = CONFIG_DIR / "hand-key.pem"
        self.cert_path = CONFIG_DIR / "hand-cert.pem"
        if not self.key_path.exists() or not self.cert_path.exists():
            key = Ed25519PrivateKey.generate()
            now = datetime.datetime.now(datetime.timezone.utc)
            name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "TailsWatch+")])
            cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
                    .public_key(key.public_key()).serial_number(x509.random_serial_number())
                    .not_valid_before(now - datetime.timedelta(days=1))
                    .not_valid_after(now + datetime.timedelta(days=3650))
                    .sign(key, None))
            self.key_path.write_bytes(key.private_bytes(serialization.Encoding.PEM,
                                                        serialization.PrivateFormat.PKCS8,
                                                        serialization.NoEncryption()))
            self.cert_path.write_bytes(cert.public_bytes(serialization.Encoding.PEM))
            os.chmod(self.key_path, 0o600)
        self.key = serialization.load_pem_private_key(self.key_path.read_bytes(), None)
        self.id = peer_id(self.key.public_key())


def open_hand_server(raw: socket.socket, identity: Identity) -> tuple[ssl.SSLSocket, str, str]:
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.set_alpn_protocols(["luma-hand/1"])
    context.load_cert_chain(identity.cert_path, identity.key_path)
    tls = context.wrap_socket(raw, server_side=True)
    nonce = secrets.token_bytes(32)
    send_frame(tls, {"t": "challenge", "nonce": nonce.hex(), "id": identity.id})
    auth = recv_frame(tls)
    public = Ed25519PublicKey.from_public_bytes(bytes.fromhex(auth["pub"]))
    public.verify(bytes.fromhex(auth["sig"]), AUTH_CONTEXT + identity.id.encode() + nonce)
    stream = auth.get("stream")
    if stream not in ("C", "I"):
        raise ValueError("bad stream kind")
    return tls, peer_id(public), stream


def open_hand_client(host: str, port: int, identity: Identity, stream: str,
                     expected_id: str | None) -> tuple[ssl.SSLSocket, str]:
    raw = socket.create_connection((host, port), timeout=15)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.set_alpn_protocols(["luma-hand/1"])
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    tls = context.wrap_socket(raw, server_hostname="luma-hand")
    cert = x509.load_der_x509_certificate(tls.getpeercert(binary_form=True))
    got_id = peer_id(cert.public_key())
    if expected_id and not hmac.compare_digest(got_id, expected_id):
        tls.close()
        raise ValueError("Luma peer certificate changed")
    challenge = recv_frame(tls)
    if challenge.get("id") != got_id:
        raise ValueError("Luma challenge identity mismatch")
    public = identity.key.public_key().public_bytes(serialization.Encoding.Raw,
                                                    serialization.PublicFormat.Raw)
    signature = identity.key.sign(AUTH_CONTEXT + got_id.encode() + bytes.fromhex(challenge["nonce"]))
    send_frame(tls, {"t": "auth", "pub": public.hex(), "sig": signature.hex(), "stream": stream})
    return tls, got_id


class Bridge:
    def __init__(self) -> None:
        self.identity = Identity()
        self.token = secrets.token_hex(16)
        self.peers: dict[str, dict] = {}
        self.lock = threading.RLock()
        self.watch: socket.socket | None = None
        self.watch_answer: tuple[str, bool] | None = None
        self.watch_answer_event = threading.Event()
        self.pending_luma: dict[tuple[str, str], socket.socket] = {}
        self.download_dir = CONFIG_DIR / "received"
        self.download_dir.mkdir(mode=0o700, exist_ok=True)

    def announce(self) -> None:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        try:
            message = json.dumps({"luma-hand": 1, "port": HAND_PORT, "id": self.identity.id,
                                  "name": "TailsWatch+"},
                                 separators=(",", ":")).encode()
            watch_message = json.dumps({"tailswatch-bridge": 1, "port": WATCH_PORT,
                                        "name": "Luma Nearby bridge", "token": self.token},
                                       separators=(",", ":")).encode()
            target = (DISCOVERY_GROUP, DISCOVERY_PORT)
            while True:
                sock.sendto(message, target)
                sock.sendto(watch_message, target)
                self.send_watch_peers()
                time.sleep(2)
        finally:
            sock.close()

    def discover(self) -> None:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("", DISCOVERY_PORT))
        membership = struct.pack("4s4s", socket.inet_aton(DISCOVERY_GROUP), socket.inet_aton("0.0.0.0"))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, membership)
        while True:
            data, address = sock.recvfrom(2048)
            try:
                message = json.loads(data.decode())
            except (UnicodeDecodeError, json.JSONDecodeError):
                continue
            if message.get("luma-hand") != 1 or not message.get("port"):
                continue
            if address[0] == self.local_ip():
                continue
            peer = {"id": message.get("id", ""), "name": message.get("name", "Luma device"),
                    "host": address[0], "port": int(message["port"])}
            # The draft announce may omit id; the TLS connection will pin it on first use.
            key = peer["id"] or f"{peer['host']}:{peer['port']}"
            with self.lock:
                self.peers[key] = peer

    @staticmethod
    def local_ip() -> str:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.connect(("8.8.8.8", 80))
            return sock.getsockname()[0]
        except OSError:
            return ""
        finally:
            sock.close()

    def peer_list(self) -> list[dict]:
        with self.lock:
            return list(self.peers.values())[:8]

    def send_watch_peers(self) -> None:
        with self.lock:
            sock = self.watch
        if not sock:
            return
        try:
            send_frame(sock, {"t": "peers", "peers": self.peer_list()})
        except OSError:
            with self.lock:
                if self.watch is sock:
                    self.watch = None

    def watch_server(self) -> None:
        server = socket.create_server(("0.0.0.0", WATCH_PORT), reuse_port=False)
        while True:
            sock, address = server.accept()
            threading.Thread(target=self.watch_session, args=(sock, address), daemon=True).start()

    def watch_session(self, sock: socket.socket, address) -> None:
        sock.settimeout(None)
        try:
            hello = recv_frame(sock)
            if hello.get("t") != "hello" or not hmac.compare_digest(hello.get("token", ""), self.token):
                sock.close()
                return
            with self.lock:
                if self.watch:
                    self.watch.close()
                self.watch = sock
            self.send_watch_peers()
            while True:
                message = recv_frame(sock)
                kind = message.get("t")
                if kind == "answer":
                    with self.lock:
                        self.watch_answer = (message.get("offer", ""), message.get("decision") == "accept")
                        self.watch_answer_event.set()
                elif kind == "send":
                    self.receive_from_watch(sock, message)
        except (ConnectionError, OSError, ValueError, json.JSONDecodeError):
            pass
        finally:
            with self.lock:
                if self.watch is sock:
                    self.watch = None
            try:
                sock.close()
            except OSError:
                pass

    def receive_from_watch(self, sock: socket.socket, message: dict) -> None:
        peer_key = message.get("peer", "")
        with self.lock:
            peer = self.peers.get(peer_key)
            if peer is None:
                peer = next((p for p in self.peers.values() if p["id"] == peer_key), None)
        if not peer:
            send_frame(sock, {"t": "error", "message": "Luma recipient is not available"})
            return
        send_frame(sock, {"t": "send-ready"})
        item = recv_frame(sock)
        size = int(item.get("size", -1))
        name = item.get("name", "nearby-file")
        if size < 0 or size > (1 << 31) or "/" in name or ".." in name:
            send_frame(sock, {"t": "receipt", "status": "failed"})
            return
        path = self.download_dir / f"watch-{int(time.time())}-{Path(name).name}"
        with path.open("wb") as target:
            remaining = size
            while remaining:
                target.write(recv_exact(sock, min(65536, remaining)))
                remaining -= min(65536, remaining)
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if digest != item.get("sha256"):
            path.unlink(missing_ok=True)
            send_frame(sock, {"t": "receipt", "status": "failed"})
            return
        try:
            self.send_file_to_luma(peer, path, name)
            send_frame(sock, {"t": "receipt", "status": "saved"})
        except Exception as exc:
            print(f"Nearby: forwarding watch file failed: {exc}")
            send_frame(sock, {"t": "receipt", "status": "failed"})
        finally:
            path.unlink(missing_ok=True)

    def send_offer_to_watch(self, name: str, path: Path, sha256: str) -> bool:
        with self.lock:
            sock = self.watch
        if not sock:
            return False
        offer = secrets.token_hex(16)
        send_frame(sock, {"t": "offer", "offer": offer, "name": name,
                          "size": path.stat().st_size, "sha256": sha256})
        self.watch_answer_event.clear()
        if not self.watch_answer_event.wait(120):
            return False
        with self.lock:
            answer = self.watch_answer
        if not answer or answer != (offer, True):
            return False
        send_frame(sock, {"t": "item", "offer": offer, "name": name,
                          "size": path.stat().st_size, "sha256": sha256})
        with path.open("rb") as source:
            while chunk := source.read(65536):
                sock.sendall(chunk)
        receipt = recv_frame(sock)
        return receipt.get("status") == "saved"

    def luma_server(self) -> None:
        raw_server = socket.create_server(("0.0.0.0", HAND_PORT), reuse_port=False)
        while True:
            raw, address = raw_server.accept()
            threading.Thread(target=self.luma_session, args=(raw, address), daemon=True).start()

    def luma_session(self, raw: socket.socket, address) -> None:
        try:
            tls, remote_id, stream = open_hand_server(raw, self.identity)
            if stream == "C":
                hello = recv_frame(tls)
                offer = recv_frame(tls)
                if hello.get("t") != "hello" or offer.get("t") != "offer":
                    raise ValueError("invalid Luma offer")
                items = offer.get("items", [])
                if not items:
                    raise ValueError("empty Luma offer")
                item = items[0]
                offer_id = offer.get("offer", secrets.token_hex(16))
                with self.lock:
                    self.pending_luma[(remote_id, offer_id)] = tls
                send_frame(tls, {"t": "answer", "offer": offer_id, "decision": "accept"})
                # Keep the control stream alive until the sender has sent its item stream.
                tls.settimeout(180)
                while True:
                    message = recv_frame(tls)
                    if message.get("t") == "bye":
                        break
            else:
                item = recv_frame(tls)
                size = int(item.get("size", -1))
                name = Path(item.get("name", "nearby-file")).name
                if size < 0 or size > (1 << 31):
                    raise ValueError("invalid item size")
                path = self.download_dir / f"luma-{int(time.time())}-{name}"
                with path.open("wb") as target:
                    remaining = size
                    while remaining:
                        chunk = tls.recv(min(65536, remaining))
                        if not chunk:
                            raise ConnectionError("Luma item ended early")
                        target.write(chunk)
                        remaining -= len(chunk)
                digest = hashlib.sha256(path.read_bytes()).hexdigest()
                if digest != item.get("sha256"):
                    path.unlink(missing_ok=True)
                    raise ValueError("Luma item integrity failure")
                if not self.send_offer_to_watch(name, path, digest):
                    print(f"Nearby: watch did not accept {name}")
                path.unlink(missing_ok=True)
        except Exception as exc:
            print(f"Nearby: Luma connection {address[0]} failed: {exc}")
        finally:
            try:
                raw.close()
            except OSError:
                pass

    def send_file_to_luma(self, peer: dict, path: Path, name: str) -> None:
        expected = peer.get("id") or None
        control, remote_id = open_hand_client(peer["host"], peer["port"], self.identity, "C", expected)
        size = path.stat().st_size
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        offer_id = secrets.token_hex(16)
        send_frame(control, {"t": "hello", "v": 1, "name": "TailsWatch+", "kind": "watch"})
        send_frame(control, {"t": "offer", "offer": offer_id, "items": [{
            "i": 0, "kind": "file", "name": name, "mime": "application/octet-stream",
            "size": size, "sha256": digest}], "total": size})
        answer = recv_frame(control)
        if answer.get("decision") != "accept":
            raise ValueError("Luma peer declined the transfer")
        item, _ = open_hand_client(peer["host"], peer["port"], self.identity, "I", remote_id)
        send_frame(item, {"t": "item", "offer": offer_id, "i": 0, "offset": 0,
                          "size": size, "name": name, "sha256": digest})
        with path.open("rb") as source:
            while chunk := source.read(65536):
                item.sendall(chunk)
        item.close()
        send_frame(control, {"t": "bye"})
        control.close()

    def run(self) -> None:
        for target in (self.announce, self.discover, self.watch_server, self.luma_server):
            threading.Thread(target=target, daemon=True).start()
        print(f"TailsWatch+ Luma Nearby bridge ready (watch token {self.token})")
        print(f"Identity: {self.identity.id}")
        try:
            while True:
                time.sleep(3600)
        except KeyboardInterrupt:
            print("Nearby bridge stopped")


if __name__ == "__main__":
    Bridge().run()
