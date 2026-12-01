# Convert the simulator's 32-bit top-down BMP screenshots to PNG (no PIL).
# usage: python tools/bmp2png.py in.bmp out.png
import struct, sys, zlib


def convert(src, dst):
    d = open(src, 'rb').read()
    off = struct.unpack_from('<I', d, 10)[0]
    w, h = struct.unpack_from('<ii', d, 18)
    top_down = h < 0
    h = abs(h)
    rows = []
    for y in range(h):
        yy = y if top_down else h - 1 - y
        row = d[off + yy * w * 4: off + (yy + 1) * w * 4]
        rgb = bytearray(w * 3)
        rgb[0::3] = row[2::4]
        rgb[1::3] = row[1::4]
        rgb[2::3] = row[0::4]
        rows.append(b'\x00' + bytes(rgb))

    def chunk(t, body):
        c = struct.pack('>I', len(body)) + t + body
        return c + struct.pack('>I', zlib.crc32(t + body) & 0xffffffff)

    png = b'\x89PNG\r\n\x1a\n'
    png += chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(b''.join(rows), 9))
    png += chunk(b'IEND', b'')
    open(dst, 'wb').write(png)


if __name__ == '__main__':
    convert(sys.argv[1], sys.argv[2])
