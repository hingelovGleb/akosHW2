import socket
import struct
import subprocess as sp
import time
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
exe = str(root / 'bin/battleship')
port = int(sys.argv[1]) if len(sys.argv) > 1 else 19087
server_addr = ('127.0.0.1', port)
processes = []

def start(role, address, *args):
    with (root / 'tests' / ('loss_' + role + str(len(processes)) + '.log')).open('w') as f:
        p = sp.Popen([exe, role, address[0], str(address[1]), *args], stdout=f, stderr=f)
    processes.append(p)
    return p

# Прокси между игроком 0 и судьёй: теряем по одному TURN, SHOT и REPLY.
# Следующий SHOT отправляем дважды.
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as proxy:
    proxy.bind(('127.0.0.1', 0))
    proxy.settimeout(.1)
    try:
        server = start('server', server_addr, '--seed=5', '--delay=10', '--log=none')
        time.sleep(.15)
        a = start('player', proxy.getsockname(), '0')
        b = start('player', server_addr, '1')
        player = None
        dropped = set()
        duplicate = False
        end = time.monotonic() + 20
        while time.monotonic() < end and any(p.poll() is None for p in processes):
            try:
                data, addr = proxy.recvfrom(2048)
            except socket.timeout:
                continue
            kind = struct.unpack_from('!I', data)[0]
            if addr == server_addr:
                target = player
            else:
                player, target = addr, server_addr
            if kind in (4, 5, 6) and kind not in dropped:
                dropped.add(kind)
                continue
            if target:
                proxy.sendto(data, target)
                if kind == 5 and not duplicate:
                    proxy.sendto(data, target)
                    duplicate = True
        assert dropped == {4, 5, 6} and duplicate
        assert all(p.wait(timeout=2) == 0 for p in processes)
        log = (root / 'tests/loss_server0.log').read_text()
        baseline = (root / 'tests/server0.log').read_text()
        def shots(s):
            return [line for line in s.splitlines() if line.startswith('Ход ') and ' -> ' in line]
        assert shots(log) == shots(baseline) and len(shots(log)) == 110
        assert 'Победил игрок 0 за 110 ходов' in log
        print('OK: потеря TURN/SHOT/REPLY и дублирование SHOT, все 110 ходов совпали')
    finally:
        for p in processes:
            if p.poll() is None:
                p.terminate()
        for p in processes:
            p.wait(timeout=3)
