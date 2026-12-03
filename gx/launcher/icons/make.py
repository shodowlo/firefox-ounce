# The launcher's icons, 168 x 168 RGBA PNGs in the order of their names, as one
# compressed file that build-nx.sh puts in the program (icons.bin).
import glob, os, zlib
from PIL import Image
here = os.path.dirname(os.path.abspath(__file__))
data = b"".join(Image.open(p).convert("RGBA").tobytes() for p in sorted(glob.glob(os.path.join(here, "[0-9]*.png"))))
open(os.path.join(here, "icons.bin"), "wb").write(zlib.compress(data, 9))
