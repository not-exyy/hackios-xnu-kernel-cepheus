"""VCLIP2 erasure decoder for TRIO exports. See camera-clip-fec.h."""
from collections import defaultdict

ROW = 672
COLUMNS = 2048
PLANES = 48
LIMIT = 128


def tables():
    # Powers of x modulo x^8 + x^4 + x^3 + x^2 + 1.
    log, exp = [0] * 256, []
    x = 1
    for i in range(255):
        log[x] = i
        exp.append(x)
        x <<= 1
        if x >= 256:
            x ^= 0x11d
    exp *= 2
    mul = tuple(bytes(exp[log[a] + log[b]] if a and b else 0 for b in range(256))
                for a in range(256))
    return mul, tuple(exp[255 - log[a]] if a else 0 for a in range(256))


MUL, INV = tables()


def coefficients(width, missing, selected, limit=LIMIT):
    # Reduce the missing columns of [Cauchy | identity] to an identity
    # matrix. Every square Cauchy submatrix is invertible, including each
    # leading minor, so no pivoting is needed.
    matrix = [bytes(INV[d ^ (limit + p)] for d in range(width)) +
              bytes(int(i == j) for j in range(len(selected)))
              for i, p in enumerate(selected)]
    for i, d in enumerate(missing):
        pivot = matrix[i].translate(MUL[INV[matrix[i][d]]])
        matrix[i] = pivot
        for j, row in enumerate(matrix):
            if j != i and row[d]:
                delta = pivot.translate(MUL[row[d]])
                matrix[j] = (int.from_bytes(row, 'little') ^
                             int.from_bytes(delta, 'little')).to_bytes(len(row), 'little')
    return matrix


class Decoder:
    def __init__(self, size, count):
        self.size = size
        self.limit = 192 if size > 160 * 1024 * 1024 else LIMIT
        self.count = count
        self.width = (count + COLUMNS - 1) // COLUMNS
        self.needed = [(count + COLUMNS - 1 - c) // COLUMNS for c in range(COLUMNS)]
        self.pending = min(count, COLUMNS)

    def accept(self, seq):
        """Count each unique CRC-checked data or parity row once."""
        col = seq % COLUMNS
        self.needed[col] -= 1
        if self.needed[col] == 0:
            self.pending -= 1

    def repair(self, rows, parity):
        # A burst usually drops the same set of planes across many columns.
        # Solve once per pattern, then apply to blocks in C via translate/XOR.
        patterns = defaultdict(list)
        for col in range(min(self.count, COLUMNS)):
            missing = tuple(i // COLUMNS for i in range(col, self.count, COLUMNS) if i not in rows)
            if missing:
                selected = tuple(p for p in range(PLANES) if p * COLUMNS + col in parity)
                patterns[missing, selected[:len(missing)]].append(col)
        repaired = 0
        for (missing, selected), columns in patterns.items():
            matrix = coefficients(self.width, missing, selected, self.limit)
            for start in range(0, len(columns), 128):
                cols = columns[start:start + 128]
                blocks = [b''.join(rows.get(d * COLUMNS + c, b'').ljust(ROW, b'\0') for c in cols)
                          for d in range(self.width)]
                blocks.extend(b''.join(parity[p * COLUMNS + c] for c in cols) for p in selected)
                for d, factors in zip(missing, matrix):
                    value = 0
                    for block, factor in zip(blocks, factors):
                        if factor:
                            value ^= int.from_bytes(block.translate(MUL[factor]), 'little')
                    decoded = value.to_bytes(len(cols) * ROW, 'little')
                    for i, c in enumerate(cols):
                        seq = d * COLUMNS + c
                        n = min(ROW, self.size - seq * ROW)
                        rows[seq] = decoded[i * ROW:i * ROW + n]
                        repaired += 1
        return repaired
