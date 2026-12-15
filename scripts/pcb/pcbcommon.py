"""Shared helpers for the PCB photo scripts (lens model, homographies)."""
import numpy as np

# Lens model (forward, used for rendering):
#   p_dist = c + (p_und - c) * (1 + k1 r^2 + k2 r^4),  r = |p_und - c| / norm


def distort_pts(p, k, c, norm):
    d = (p - c) / norm
    r2 = (d ** 2).sum(-1, keepdims=True)
    return c + (p - c) * (1 + k[0] * r2 + k[1] * r2 * r2)


def undistort_pts(p, k, c, norm, iters=8):
    d = (p - c) / norm
    u = d.copy()
    for _ in range(iters):
        r2 = (u ** 2).sum(-1, keepdims=True)
        u = d / (1 + k[0] * r2 + k[1] * r2 * r2)
    return c + u * norm


def apply_h(H, p):
    p = np.asarray(p, np.float64)
    q = p @ H[:, :2].T + H[:, 2]
    return q[..., :2] / q[..., 2:3]
