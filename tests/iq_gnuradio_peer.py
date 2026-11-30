# iq_gnuradio_peer.py - the OTHER PROCESS of tests/test_iq_net_gnuradio.cpp: a few GNU Radio flowgraphs, each one end of a network I/Q link
# with FoxSDR, built from GNU Radio's own blocks. Run by that test with the Python of an installed GNU Radio; nothing here installs or
# downloads anything. EVERY ADDRESS IS 127.0.0.1: the publisher binds it, everything else connects or sends to it. (GNU Radio's UDP Source
# block is deliberately not used: it takes no address to bind.)
#
#   pub    <port> <f32|s16> [key]     ZMQ PUB Sink (binds): the test pattern, repeating, at 48 kS/s
#   sub    <port> <file> <samples>    ZMQ SUB Source (connects): the first <samples> complex samples into <file>
#   tcp    <port> <file> <samples>    the same from a raw TCP stream, with a plain Python socket: GNU Radio 3.10.12's own TCP Source does not
#                                     start as a client on Windows (its os.dup of a socket raises "Bad file descriptor")
#   udp    <port>                     UDP Sink (sends): the test pattern, repeating, at 48 kS/s, 184 samples to a datagram, no header
#
# THE PATTERN (the test computes it too): sample k of a cycle of 4096 is  I = (k - 2048) / 4096,  Q = (2047 - k) / 4096; every value is exact
# in a 32-bit float. As 16-bit pairs: I = k - 2048, Q = 2047 - k.
#
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import array
import os
import socket
import sys
import threading
import time

from gnuradio import blocks, gr, network, zeromq

CYCLE = 4096
LIFE_S = 90   # whatever happens, this process ends


def pattern_f32():
    return [complex((k - 2048) / 4096.0, (2047 - k) / 4096.0) for k in range(CYCLE)]


def pattern_s16():
    out = array.array('h')
    for k in range(CYCLE):
        out.append(k - 2048)
        out.append(2047 - k)
    return out


def main():
    mode = sys.argv[1]
    port = int(sys.argv[2])
    watchdog = threading.Timer(LIFE_S, lambda: os._exit(3))
    watchdog.daemon = True
    watchdog.start()
    tb = gr.top_block()
    if mode == 'pub':
        fmt = sys.argv[3]
        key = sys.argv[4] if len(sys.argv) > 4 else ''
        if fmt == 'f32':
            src = blocks.vector_source_c(pattern_f32(), True)
            item = gr.sizeof_gr_complex
            rate = blocks.throttle(item, 48000)
            vlen = 1
        else:
            # 16-bit I/Q: ONE ITEM IS ONE I,Q PAIR (vector length 2). With single shorts as items GNU Radio may cut a message between I and Q,
            # and FoxSDR drops a message that is not whole samples.
            src = blocks.vector_source_s(list(pattern_s16()), True, 2)
            item = gr.sizeof_short
            vlen = 2
            rate = blocks.throttle(item * 2, 48000)
        # item size, vector length, address, timeout, pass tags (off: its header is not samples), high water mark, key, drop on it, BIND
        sink = zeromq.pub_sink(item, vlen, 'tcp://127.0.0.1:%d' % port, 100, False, -1, key, True, True)
        tb.connect(src, rate, sink)
    elif mode == 'tcp':
        path = sys.argv[3]
        want = int(sys.argv[4]) * 8
        with socket.create_connection(('127.0.0.1', port), timeout=30) as s, open(path, 'wb') as f:
            have = 0
            while have < want:
                data = s.recv(min(65536, want - have))
                if not data:
                    break
                f.write(data)
                have += len(data)
        print('plain TCP client done', flush=True)
        os._exit(0 if have == want else 1)
    elif mode == 'sub':
        path = sys.argv[3]
        count = int(sys.argv[4])
        src = zeromq.sub_source(gr.sizeof_gr_complex, 1, 'tcp://127.0.0.1:%d' % port, 100, False, -1, '', False)
        head = blocks.head(gr.sizeof_gr_complex, count)
        sink = blocks.file_sink(gr.sizeof_gr_complex, path, False)
        sink.set_unbuffered(True)
        tb.connect(src, head, sink)
    elif mode == 'udp':
        src = blocks.vector_source_c(pattern_f32(), True)
        rate = blocks.throttle(gr.sizeof_gr_complex, 48000)
        sink = network.udp_sink(gr.sizeof_gr_complex, 1, '127.0.0.1', port, 0, 1472, False)
        tb.connect(src, rate, sink)
    else:
        raise SystemExit('unknown mode ' + mode)
    print('flowgraph starting: %s, GNU Radio %s' % (mode, gr.version()), flush=True)
    tb.start()
    if mode == 'sub':
        # The Head block ends the stream after <samples>; the file's size says when that has happened.
        while not (os.path.exists(path) and os.path.getsize(path) >= count * 8):
            time.sleep(0.05)
        print('flowgraph done', flush=True)
        os._exit(0)
    else:
        time.sleep(LIFE_S - 5)
        tb.stop()
        tb.wait()


if __name__ == '__main__':
    main()
