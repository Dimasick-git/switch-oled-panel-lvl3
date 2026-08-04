#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Замена host-утилит hekate (lz77 и bin2c) на Python.

ЗАЧЕМ. На этой машине нет ни одного родного компилятора: msys64 идёт без gcc и
без базы pacman, gcc из devkitPro не запускается (в его каталоге нет msys-2.0.dll).
Собрать две крошечные утилиты нечем, а без них не собирается обёртка загрузчика.
Само ядро hekate собирается прекрасно — devkitARM на месте.

Формат потока взят из tools/lz/lz.c (LZ_Compress), а не выдуман:
  out[0]              = маркер: САМЫЙ РЕДКИЙ байт входа;
  литерал             = сам байт; если байт равен маркеру, за ним дописывается 0x00;
  совпадение          = маркер, затем длина и смещение переменной длины (по 7 бит,
                        старший бит = «есть продолжение»).
Совпадение берётся, только если оно окупается — пороги те же, что в оригинале.

Декодер в hekate не трогаем, поэтому кодировать надо ровно так и никак иначе.
"""
import sys, os


def write_varsize(x):
    y = x >> 3
    n = 5
    while n >= 2:
        if y & 0xFE000000:
            break
        y = (y << 7) & 0xFFFFFFFF
        n -= 1
    out = bytearray()
    for i in range(n - 1, -1, -1):
        b = (x >> (i * 7)) & 0x7F
        if i > 0:
            b |= 0x80
        out.append(b)
    return bytes(out)


LZ_MAX_OFFSET = 100000


def compress(data):
    n = len(data)
    if n < 1:
        return b""

    # Маркер — наименее частый байт. Так его почти не приходится экранировать.
    hist = [0] * 256
    for b in data:
        hist[b] += 1
    marker = hist.index(min(hist))

    out = bytearray([marker])

    # Поиск совпадений по хеш-цепочкам: перебор всех смещений, как в оригинале,
    # на Python занял бы часы. Цепочка по трём байтам даёт тот же результат на
    # практике и укладывается в секунды.
    chains = {}
    inpos = 0
    while inpos < n:
        bestlength = 3
        bestoffset = 0
        bytesleft = n - inpos

        if bytesleft > 3:
            key = data[inpos:inpos + 3]
            cand = chains.get(key)
            if cand:
                # Свежие позиции полезнее старых: смещение меньше, кодируется короче.
                for pos in reversed(cand[-64:]):
                    offset = inpos - pos
                    if offset < 3 or offset > LZ_MAX_OFFSET:
                        continue
                    maxlength = bytesleft if bytesleft < offset else offset
                    if maxlength <= bestlength:
                        continue
                    length = 0
                    while length < maxlength and data[inpos + length] == data[pos + length]:
                        length += 1
                    if length > bestlength:
                        bestlength = length
                        bestoffset = offset

            take = (bestlength >= 8 or
                    (bestlength == 4 and bestoffset <= 0x7F) or
                    (bestlength == 5 and bestoffset <= 0x3FFF) or
                    (bestlength == 6 and bestoffset <= 0x1FFFFF) or
                    (bestlength == 7 and bestoffset <= 0x0FFFFFFF))
        else:
            take = False

        if take:
            out.append(marker)
            out += write_varsize(bestlength)
            out += write_varsize(bestoffset)
            for k in range(bestlength):
                p = inpos + k
                if p + 3 <= n:
                    chains.setdefault(data[p:p + 3], []).append(p)
            inpos += bestlength
        else:
            sym = data[inpos]
            out.append(sym)
            if sym == marker:
                out.append(0)
            if inpos + 3 <= n:
                chains.setdefault(data[inpos:inpos + 3], []).append(inpos)
            inpos += 1

    return bytes(out)


def do_lz77(path):
    data = open(path, "rb").read()
    half = len(data) // 2
    parts = [data[:half], data[half:]]
    for i, part in enumerate(parts):
        out = compress(part)
        with open("%s.%02d.lz" % (path, i), "wb") as f:
            f.write(out)
        sys.stderr.write("  %s.%02d.lz: %d -> %d байт\n" % (path, i, len(part), len(out)))


def do_bin2c(path):
    ident = "".join(c if c.isalnum() else "_" for c in os.path.basename(path))
    data = open(path, "rb").read()
    sys.stdout.write('static const unsigned char __attribute__((section ("._%s"))) %s[] = {' % (ident, ident))
    for i, b in enumerate(data):
        if i:
            sys.stdout.write(", ")
        if (i % 11) == 0:
            sys.stdout.write("\n\t")
        sys.stdout.write("0x%.2x" % b)
    sys.stdout.write("\n};\n")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.stderr.write("usage: lzpy.py lz77|bin2c <file>\n")
        sys.exit(1)
    if sys.argv[1] == "lz77":
        do_lz77(sys.argv[2])
    else:
        do_bin2c(sys.argv[2])
