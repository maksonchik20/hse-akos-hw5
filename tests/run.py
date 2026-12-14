#!/usr/bin/env python3
"""Проверки UDP-обмена, правил модели и переподключений."""
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / 'build'
IP = '127.0.0.1'


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def fields(line):
    return dict(word.split('=', 1) for word in line.split(' detail=', 1)[0].split() if '=' in word)


def verify(log):
    lines = log.read_text().splitlines()
    require(sum(line.startswith('SUMMARY ') for line in lines) == 1, 'нужен один SUMMARY')
    totals = fields(lines[-1])
    pending, seen, codes = set(), set(), []
    flowerToRequest, requestToGardener, gardenerToChoice, flowerToDeath = {}, {}, {}, {}
    busy, last_time = 0, 0
    for line in lines[:-1]:
        event = fields(line)
        code = event['event']
        flower, gardener, request, tick = (int(event[k]) for k in ('flower', 'gardener', 'request', 't'))
        require(tick >= last_time, 'время уменьшилось')
        last_time = tick
        if flower in flowerToDeath:
            require(tick == flowerToDeath[flower] and code in ('CANCEL', 'DRIED'), 'активность погибшего цветка')
        if code in ('DRIED', 'OVERWATER'):
            flowerToDeath[flower] = tick
        codes.append(code)
        if code == 'REQUEST':
            require(request not in seen and flower not in flowerToRequest, 'повторная заявка')
            seen.add(request)
            pending.add(request)
            flowerToRequest[flower] = request
        elif code == 'CHOICE':
            require(pending and request == min(pending) and gardener not in requestToGardener.values(), 'FIFO/занятость')
            gardenerToChoice[gardener] = request
        elif code == 'ACCEPT':
            require(flowerToRequest[flower] == request and gardenerToChoice[gardener] == request, 'приём чужой заявки')
            require(request in pending and gardener not in requestToGardener.values(), 'двойное обслуживание')
            pending.remove(request)
            requestToGardener[request] = gardener
        elif code == 'WATER_START':
            require(requestToGardener[request] == gardener, 'полив чужим садовником')
            busy = max(busy, len(requestToGardener))
        elif code == 'CONFLICT':
            require(gardenerToChoice[gardener] == request and requestToGardener[request] != gardener, 'ложный конфликт')
        elif code in ('COMPLETE', 'CANCEL'):
            require(flowerToRequest.pop(flower) == request, 'повторное завершение заявки')
            if request in requestToGardener:
                require(requestToGardener.pop(request) == gardener, 'завершение чужой заявки')
            else:
                require(code == 'CANCEL', 'завершение без полива')
                pending.remove(request)
    require(int(totals['time']) >= last_time, 'итог раньше последнего события')
    require(len(seen) == codes.count('COMPLETE') + codes.count('CANCEL') + len(pending) + len(requestToGardener),
            'потерянная заявка')
    return totals, codes, busy


class Run:
    def __init__(self, case='ordinary', **keyToOverride):
        self.temp = tempfile.TemporaryDirectory(prefix='flowers-udp-')
        self.path = Path(self.temp.name)
        self.processes, self.streams, self.observers = [], [], []
        self.checked = set()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind((IP, 0))
            self.port = probe.getsockname()[1]
        keyToValue = dict(line.split('=', 1) for line in (ROOT / 'configs' / (case + '.conf')).read_text().splitlines())
        keyToValue['delay-ms'] = '30'
        keyToValue.update((key.replace('_', '-'), str(value)) for key, value in keyToOverride.items())
        config = self.path / 'input.conf'
        config.write_text(''.join(f'{key}={value}\n' for key, value in keyToValue.items()))
        self.log = self.path / '0/events.log'
        self.server = self.launch('server', self.port, config)
        try:
            self.wait_text(self.output(self.server), b'READY', self.server)
        except Exception:
            self.close()
            raise

    def launch(self, role, port=None, *args):
        folder = self.path / str(len(self.processes))
        folder.mkdir()
        out, err = (open(folder / name, 'wb') for name in ('stdout', 'stderr'))
        self.streams += [out, err]
        p = subprocess.Popen([str(BUILD / role), IP, str(port or self.port), *map(str, args)],
                             cwd=folder, stdout=out, stderr=err)
        self.processes.append(p)
        if role == 'observer':
            self.observers.append(p)
        return p

    def output(self, process):
        return self.path / str(self.processes.index(process)) / 'stdout'

    def wait_text(self, path, text, process=None, timeout=8):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if path.exists() and text in path.read_bytes():
                return
            if process and process.poll() is not None:
                break
            time.sleep(.01)
        raise AssertionError('не дождались ' + repr(text))

    def expect(self, p, codes=(0,), timeout=9):
        actual = p.wait(timeout=timeout)
        err = self.path / str(self.processes.index(p)) / 'stderr'
        require(actual in codes, f'код {actual}, ожидалось {codes}: {err.read_text()}')
        require(not any(text in err.read_text() for text in ('Sanitizer', 'runtime error:')), 'ошибка санитайзера')
        self.checked.add(p)

    def workers(self, flowers=1, gardeners=1):
        return [self.launch(role, None, i) for role, count in [('flower', flowers), ('gardener', gardeners)]
                for i in range(1, count + 1)]

    def stop(self):
        self.server.send_signal(signal.SIGINT)
        self.expect(self.server, (130,))

    def finish(self, server_code=0):
        self.expect(self.server, (server_code,))
        for p in self.processes[1:]:
            if p not in self.checked:
                self.expect(p)
        for p in self.observers:
            if p.returncode == 0:
                require(self.output(p).read_bytes() == self.log.read_bytes(), 'наблюдатель потерял события')
        return verify(self.log)

    def close(self):
        for p in self.processes:
            if p.poll() is None:
                p.kill()
            p.wait()
        for stream in self.streams:
            stream.close()
        self.temp.cleanup()


def scenario(case):
    run = Run(case)
    try:
        run.launch('observer')
        caseToCounts = {'ordinary': (1, 1), 'conflict': (8, 4), 'drought': (3, 1), 'overwater': (1, 1)}
        run.workers(*caseToCounts[case])
        totals, codes, busy = run.finish()
        if case == 'overwater':
            require(totals['reason'] == 'all_inactive' and 'OVERWATER' in codes, 'перелив')
        elif case == 'drought':
            require('DRIED' in codes and 'CANCEL' in codes, 'засыхание очереди')
        else:
            require('RECOVERY_END' in codes and totals['reason'] == 'time_limit', 'цикл полива')
            if case == 'conflict':
                require(busy >= 2, 'садовники не поливали параллельно')
    finally:
        run.close()


def observers():
    run = Run(duration=0)
    try:
        viewers = [run.launch('observer') for _ in range(3)]
        run.workers()
        for p in viewers:
            run.wait_text(run.output(p), b'event=WATER_START', p)
        viewers[0].send_signal(signal.SIGINT)
        run.expect(viewers[0], (0, 130))
        run.observers.remove(viewers[0])
        newcomer = run.launch('observer')
        run.wait_text(run.output(newcomer), b'event=RECOVERY_END', newcomer)
        require(run.server.poll() is None, 'отключение наблюдателя остановило сервер')
        run.stop()
        run.finish(130)
    finally:
        run.close()


def reconnect():
    run = Run(duration=0, water_duration=120)
    try:
        run.launch('observer')
        flower, gardener = run.workers()
        run.wait_text(run.log, b'event=WATER_START', run.server)
        duplicate = run.launch('gardener', None, 1)
        run.expect(duplicate, (2,))
        gardener.kill()
        run.expect(gardener, (-signal.SIGKILL,))
        flower.send_signal(signal.SIGINT)
        run.expect(flower, (0, 130))
        run.launch('flower', None, 1)
        time.sleep(2.2)
        require(run.server.poll() is None, 'разрыв соединений остановил сервер')
        run.launch('gardener', None, 1)
        run.wait_text(run.log, b'event=WATER_END', run.server)
        run.stop()
        _, codes, _ = run.finish(130)
        require('COMPLETE' in codes, 'новый садовник не завершил прежний полив')
    finally:
        run.close()


class Proxy:
    def __init__(self, server_port):
        self.front = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.front.bind((IP, 0))
        self.port = self.front.getsockname()[1]
        self.back = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.back.connect((IP, server_port))
        self.stopped = threading.Event()
        self.dropped = False
        self.thread = threading.Thread(target=self.pump)
        self.thread.start()

    def pump(self):
        client = None
        received = 0
        while not self.stopped.is_set():
            for fd in select.select([self.front, self.back], [], [], .05)[0]:
                try:
                    if fd is self.front:
                        data, client = fd.recvfrom(4096)
                        received += 1
                        self.back.send(data)
                        if received > 1:
                            self.back.send(data)  # UDP может доставить команду повторно.
                    else:
                        data = fd.recv(4096)
                        if not self.dropped:
                            self.dropped = True
                        elif client:
                            self.front.sendto(data, client)
                except ConnectionRefusedError:
                    pass

    def close(self):
        self.stopped.set()
        self.thread.join()
        self.front.close()
        self.back.close()


def shutdown():
    for wait_event, water, recovery in [(b'event=WATER_START', 1000000, 2),
                                       (b'event=RECOVERY_START', 1, 1000000)]:
        run = Run(duration=0, water_duration=water, recovery_duration=recovery)
        try:
            run.launch('observer')
            run.workers()
            run.wait_text(run.log, wait_event, run.server)
            run.stop()
            run.finish(130)
        finally:
            run.close()


def lossy_udp():
    run = Run(duration=40, death_threshold=1000)
    proxy = Proxy(run.port)
    try:
        run.launch('observer')
        run.launch('flower', None, 1)
        run.launch('gardener', proxy.port, 1)
        _, codes, _ = run.finish()
        require(proxy.dropped and codes.count('COMPLETE') >= 2, 'повторы UDP не проверены')
    finally:
        proxy.close()
        run.close()


def gardener_after_overwater():
    run = Run('overwater', flowers=2, duration=200, death_threshold=1000)
    try:
        run.launch('observer')
        run.workers(2, 1)
        totals, codes, _ = run.finish()
        require(codes.count('OVERWATER') == 2 and totals['reason'] == 'all_inactive',
                'садовник остановился после гибели первого цветка')
    finally:
        run.close()


def invalid_input():
    valid = (ROOT / 'configs/ordinary.conf').read_text()
    broken = [valid.replace('flowers=1', 'flowers=-1'), valid.replace('duration=20', 'duration=abc'),
              valid.replace('delay-ms=100', 'delay-ms=0'), valid.replace('speeds=1', 'speeds=1,2'),
              valid.replace('death-threshold=10', 'death-threshold=2'), valid + 'flowers=1\n',
              valid.replace('flowers=1\n', ''), valid + 'unknown=1\n', valid + '\0',
              valid.replace('flowers=1', 'flowers=18446744073709551616')]
    with tempfile.TemporaryDirectory() as folder:
        config = Path(folder) / 'input.conf'
        for content in broken:
            config.write_text(content)
            result = subprocess.run([str(BUILD / 'server'), IP, '5000', str(config)],
                                    cwd=folder, capture_output=True, timeout=3)
            require(result.returncode == 2 and result.stderr, 'ошибочная конфигурация принята')
        config.write_text(valid)
        for ip, port in [('invalid', '5000'), (IP, '0'), (IP, '65536')]:
            result = subprocess.run([str(BUILD / 'server'), ip, port, str(config)],
                                    cwd=folder, capture_output=True, timeout=3)
            require(result.returncode != 0 and result.stderr, 'ошибочный адрес принят')


if __name__ == '__main__':
    checks = [(case, lambda case=case: scenario(case)) for case in ('ordinary', 'conflict', 'drought', 'overwater')]
    checks += [('наблюдатели и переподключение', observers), ('перезапуск работников', reconnect),
               ('остановка сервера при долгом ожидании', shutdown),
               ('потеря ответа и повтор UDP-команд', lossy_udp),
               ('работа садовника после перелива', gardener_after_overwater), ('ошибочные входные данные', invalid_input)]
    for name, check in checks:
        check()
        print('OK ' + name, flush=True)
    print(f'{len(checks)}/{len(checks)} пройдено')
