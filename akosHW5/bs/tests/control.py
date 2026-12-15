import subprocess as sp
import time
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
exe = str(root / 'bin/battleship')
port = sys.argv[1] if len(sys.argv) > 1 else '19086'
processes = []

def start(role, *args, **kwargs):
    path = root / 'tests' / ('control_' + role + str(len(processes)) + '.log')
    with path.open('w') as f:
        p = sp.Popen([exe, role, '127.0.0.1', port, *args], stdout=f, stderr=f, **kwargs)
    processes.append(p)
    return p, path

def wait_for(path, text):
    for _ in range(100):
        if text in path.read_text():
            return
        time.sleep(.05)
    raise AssertionError(text)

def control(action, role):
    sp.run([exe, 'control', '127.0.0.1', port, action, role], check=True, timeout=3)

try:
    server, log = start('server', '--seed=5', '--delay=100', '--log=none')
    wait_for(log, 'Ожидание игроков')
    a, _ = start('player', '0')
    b, _ = start('player', '1')
    o, _ = start('observer')
    wait_for(log, 'Ход   5.')
    control('off', '0')
    assert a.wait(timeout=3) == 0
    wait_for(log, 'Игрок 0 отключился')
    before = [s for s in log.read_text().splitlines() if s.startswith("Ход ") and " -> " in s]
    time.sleep(.4)
    assert [s for s in log.read_text().splitlines() if s.startswith("Ход ") and " -> " in s] == before
    assert server.poll() is None
    control('on', '0')
    a, _ = start('player', '0')
    wait_for(log, 'Ход  10.')
    control('off', 'observers')
    assert o.wait(timeout=3) == 0
    control('on', 'observers')
    o, obs = start('observer')
    wait_for(obs, 'Текущее состояние')
    server.terminate()
    assert server.wait(timeout=3) == 143
    for p in (a, b, o):
        assert p.wait(timeout=3) == 0
    assert 'Бой прерван сигналом 15' in obs.read_text()
    print('OK: управление клиентами и завершение при SIGTERM')

    server, log = start('server', '-c', str(root / 'configs/rectangle.cfg'), '--log=none')
    wait_for(log, 'Ожидание игроков')
    a, _ = start('player', '0')
    b, _ = start('player', '1')
    assert server.wait(timeout=5) == 0
    assert a.wait(timeout=3) == b.wait(timeout=3) == 0
    assert 'Лимит 4 ходов: ничья' in log.read_text()
    print('OK: прямоугольное поле, лимит ходов')

    server, log = start('server', '--a=human', '--seed=5', '--log=none')
    wait_for(log, 'Ожидание игроков')
    a, human = start('player', '0', stdin=sp.PIPE)
    b, _ = start('player', '1')
    wait_for(human, 'Ваш выстрел')
    time.sleep(1.7)
    assert a.poll() is None and 'Игрок 0 отключился' not in log.read_text()
    server.terminate()
    assert server.wait(timeout=3) == 143
    assert a.wait(timeout=3) == b.wait(timeout=3) == 0
    print('OK: human, heartbeat и завершение без ввода координат')
finally:
    for p in processes:
        if p.poll() is None:
            p.terminate()
    for p in processes:
        p.wait(timeout=3)
