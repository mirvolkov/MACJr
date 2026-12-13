# pipes.py's child: writes three lines to the descriptor in argv[1].
import os
import sys

fd = int(sys.argv[1])
for i in range(3):
    os.write(fd, ("line %d\n" % i).encode())
os.close(fd)
