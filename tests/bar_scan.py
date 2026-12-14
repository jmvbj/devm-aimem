import sys, mmap
f = open('/dev/shm/aimem_ivshmem', 'rb')
m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
pages = len(m) // 4096
nonzero = 0
pat5a = 0
for i in range(pages):
    chunk = m[i*4096:(i+1)*4096]
    if chunk.count(0) != 4096:
        nonzero += 1
        if chunk[100] == 0x5A: pat5a += 1
print("%s: device memory %d MiB, non-zero 4 KiB pages: %d (safety pattern 0x5A: %d)" % (sys.argv[1], len(m) >> 20, nonzero, pat5a))