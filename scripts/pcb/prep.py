"""Precompute trace-response maps for tracing: red channel, CLAHE, white-tophat; and a silkscreen mask.
usage: python3 -I prep.py IMAGE OUTPREFIX   -> OUTPREFIX_t.png (trace response), OUTPREFIX_silk.png"""
import sys, cv2, numpy as np
img = cv2.imread(sys.argv[1], cv2.IMREAD_COLOR)
b, g, r = cv2.split(img)
cl = cv2.createCLAHE(clipLimit=3.0, tileGridSize=(76, 72)).apply(r)
cl = cv2.GaussianBlur(cl, (0, 0), 1.2)
t = cv2.morphologyEx(cl, cv2.MORPH_TOPHAT, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (35, 35)))
silk = ((b.astype(int) > 150) & (g.astype(int) > 160) & (r.astype(int) > 150)).astype(np.uint8) * 255
silk = cv2.morphologyEx(silk, cv2.MORPH_OPEN, np.ones((3, 3), np.uint8))
cv2.imwrite(sys.argv[2] + '_t.png', t)
cv2.imwrite(sys.argv[2] + '_cl.png', cl)
cv2.imwrite(sys.argv[2] + '_silk.png', silk)
