"""Full-size enhanced layers for the netapp: <name>_enh.jpg (red-channel CLAHE, grey) and <name>_seg.jpg
(trace segmentation, one random colour per connected copper region, silkscreen grey, blended 70/30 with photo).
usage: layers.py IMG OUTPREFIX"""
import sys, cv2, numpy as np
img = cv2.imread(sys.argv[1], cv2.IMREAD_COLOR); out = sys.argv[2]
b, g, r = cv2.split(img)
cl = cv2.createCLAHE(3.0, (76, 72)).apply(r)
cv2.imwrite(out + '_enh.jpg', cl, [cv2.IMWRITE_JPEG_QUALITY, 88])
silk = (b > 150) & (g > 160) & (r > 150)
rr = cv2.GaussianBlur(cl, (0, 0), 1.0).astype(np.float32)
th = cv2.morphologyEx(rr, cv2.MORPH_TOPHAT, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (31, 31)))
m = ((th > 40) & ~silk).astype(np.uint8)
m = cv2.morphologyEx(m, cv2.MORPH_OPEN, np.ones((2, 2), np.uint8))
n, lab = cv2.connectedComponents(m, connectivity=4)
col = np.random.default_rng(3).integers(70, 256, (n, 3)).astype(np.uint8); col[0] = 0
vis = col[lab]; vis[silk] = (110, 110, 110)
vis = (0.7 * vis + 0.3 * img).astype(np.uint8)
cv2.imwrite(out + '_seg.jpg', vis, [cv2.IMWRITE_JPEG_QUALITY, 88])
print(n)
