#!/usr/bin/env python3
import sys

def rangeset(src):
    src_set = src.split(',')
    num_set = [int(item) for item in src_set]
    return [(num_set[i], num_set[i+1]) for i in range(1, len(num_set), 2)]

def sdat2img(transfer_list, new_dat, out_img):
    BLOCK_SIZE = 4096
    with open(transfer_list, 'r') as f:
        version = int(f.readline())
        new_blocks = int(f.readline())
        if version >= 2:
            f.readline()
            f.readline()
        commands = []
        max_blk = 0
        for line in f:
            line = line.strip().split(' ')
            if line[0] == 'new':
                rs = rangeset(line[1])
                commands.append(rs)
                for _, end in rs:
                    if end > max_blk:
                        max_blk = end

    with open(new_dat, 'rb') as f_in, open(out_img, 'wb') as f_out:
        f_out.truncate(max_blk * BLOCK_SIZE)
        for rs in commands:
            for begin, end in rs:
                f_out.seek(begin * BLOCK_SIZE)
                f_out.write(f_in.read((end - begin) * BLOCK_SIZE))
    print(f"Wrote {out_img} ({max_blk * BLOCK_SIZE} bytes)")

if __name__ == '__main__':
    sdat2img(sys.argv[1], sys.argv[2], sys.argv[3])
