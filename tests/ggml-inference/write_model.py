"""The tiny GGUF v3 model tests/vendor-ggml.py loads, and its expected output."""
import math, struct, sys

def string(text):
    data = text.encode()
    return struct.pack('<Q', len(data)) + data

W1 = [[(r * 4 + c) % 7 * 0.25 - 0.75 for c in range(4)] for r in range(8)]
B1 = [0.1 * r - 0.3 for r in range(8)]
W2 = [[((r * 8 + c) * 5) % 9 * 0.125 - 0.5 for c in range(8)] for r in range(3)]
B2 = [0.05, -0.1, 0.2]
X = [0.5, -1.0, 2.0, 0.25]

def expected():
    hidden = [max(0.0, sum(W1[r][c] * X[c] for c in range(4)) + B1[r]) for r in range(8)]
    logits = [sum(W2[r][c] * hidden[c] for c in range(8)) + B2[r] for r in range(3)]
    top = max(logits)
    e = [math.exp(v - top) for v in logits]
    return [v / sum(e) for v in e]

def write(path):
    tensors = [('w1', [4, 8], [v for row in W1 for v in row]), ('b1', [8], B1),
               ('w2', [8, 3], [v for row in W2 for v in row]), ('b2', [3], B2)]
    kv = string('general.name') + struct.pack('<I', 8) + string('dyn-tiny-mlp')
    kv += string('dyn.inputs') + struct.pack('<I', 4) + struct.pack('<I', 4)
    head = b'GGUF' + struct.pack('<IQQ', 3, len(tensors), 2) + kv
    data = b''
    for name, shape, values in tensors:
        head += string(name) + struct.pack('<I', len(shape)) + b''.join(struct.pack('<Q', n) for n in shape)
        head += struct.pack('<IQ', 0, len(data))
        data += struct.pack(f'<{len(values)}f', *values)
        data += bytes(-len(data) % 32)
    head += bytes(-len(head) % 32)
    with open(path, 'wb') as out:
        out.write(head + data)

if __name__ == '__main__':
    write(sys.argv[1])
    print(' '.join(f'{p:.6f}' for p in expected()))
