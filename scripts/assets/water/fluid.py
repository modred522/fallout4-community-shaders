# SPDX-License-Identifier: GPL-3.0-or-later
"""Small free-surface liquid solver: moving least squares material points (Hu et al. 2018) with a stiff equation of state.

The box is periodic in x and y, has a floor with hills (at least at z = 2) and an open top. Lengths are in grid cells, the
rest density is 1. The liquid holds together until its negative pressure reaches `cohesion`; `surface` is its surface tension.
"""
from __future__ import annotations

import numpy as np
from numba import get_num_threads, njit, prange

SLAB = 8                                                 # width of the work strips; the grid must hold an even number of them


@njit(parallel=True, fastmath=True)
def _order(X, nx, count, start, order):
    """Particle numbers grouped by x strip (counting sort, one histogram per block of particles)."""
    n, b, s = X.shape[0], count.shape[0], count.shape[1]
    m = (n + b - 1) // b
    for t in prange(b):
        count[t] = 0
        for i in range(t * m, min(n, (t + 1) * m)):
            count[t, int(X[i, 0]) // SLAB] += 1
    c = 0
    for k in range(s):
        start[k] = c
        for t in range(b):
            count[t, k], c = c, c + count[t, k]
    start[s] = c
    for t in prange(b):
        for i in range(t * m, min(n, (t + 1) * m)):
            k = int(X[i, 0]) // SLAB
            order[count[t, k]] = i
            count[t, k] += 1


@njit(parallel=True, fastmath=True)
def _mass(X, order, start, M, m):
    nx, ny, nz = M.shape
    M[:] = 0
    for c in range(2):
        for h in prange((len(start) - 1) // 2):
            k, w = 2 * h + c, np.empty((3, 3), np.float32)
            for o in range(start[k], start[k + 1]):
                p = order[o]
                bx, by, bz = int(X[p, 0] + .5) - 1, int(X[p, 1] + .5) - 1, int(X[p, 2] + .5) - 1
                for a, b in ((0, X[p, 0] - bx), (1, X[p, 1] - by), (2, X[p, 2] - bz)):
                    w[a, 0], w[a, 1], w[a, 2] = .5 * (1.5 - b) ** 2, .75 - (b - 1) ** 2, .5 * (b - .5) ** 2
                for i in range(3):
                    ii = (bx + i) % nx
                    for j in range(3):
                        jj, v = (by + j) % ny, m * w[0, i] * w[1, j]
                        for l in range(3):
                            M[ii, jj, bz + l] += v * w[2, l]


@njit(parallel=True, fastmath=True)
def _momentum(X, V, C, order, start, M, P, m, dt, K, gamma, cohesion, visc):
    nx, ny, nz = M.shape
    P[:] = 0
    for c in range(2):
        for h in prange((len(start) - 1) // 2):
            k, w = 2 * h + c, np.empty((3, 3), np.float32)
            for o in range(start[k], start[k + 1]):
                p = order[o]
                bx, by, bz = int(X[p, 0] + .5) - 1, int(X[p, 1] + .5) - 1, int(X[p, 2] + .5) - 1
                fx, fy, fz = X[p, 0] - bx, X[p, 1] - by, X[p, 2] - bz
                for a, b in ((0, fx), (1, fy), (2, fz)):
                    w[a, 0], w[a, 1], w[a, 2] = .5 * (1.5 - b) ** 2, .75 - (b - 1) ** 2, .5 * (b - .5) ** 2
                r = np.float32(0)
                for i in range(3):
                    ii = (bx + i) % nx
                    for j in range(3):
                        jj, v = (by + j) % ny, w[0, i] * w[1, j]
                        for l in range(3):
                            r += v * w[2, l] * M[ii, jj, bz + l]
                pr = max(-cohesion, K * (r ** gamma - 1))
                s = -4 * dt * m / r                      # stress term of MLS-MPM: volume = m / density
                c00, c01, c02, c10, c11, c12, c20, c21, c22 = C[p, 0], C[p, 1], C[p, 2], C[p, 3], C[p, 4], C[p, 5], C[p, 6], C[p, 7], C[p, 8]
                a00, a11, a22 = m * c00 + s * (2 * visc * c00 - pr), m * c11 + s * (2 * visc * c11 - pr), m * c22 + s * (2 * visc * c22 - pr)
                e01, e02, e12 = s * visc * (c01 + c10), s * visc * (c02 + c20), s * visc * (c12 + c21)
                for i in range(3):
                    ii, dx = (bx + i) % nx, i - fx
                    for j in range(3):
                        jj, dy, v = (by + j) % ny, j - fy, w[0, i] * w[1, j]
                        for l in range(3):
                            q, dz = v * w[2, l], l - fz
                            P[ii, jj, bz + l, 0] += q * (m * V[p, 0] + a00 * dx + (m * c01 + e01) * dy + (m * c02 + e02) * dz)
                            P[ii, jj, bz + l, 1] += q * (m * V[p, 1] + (m * c10 + e01) * dx + a11 * dy + (m * c12 + e12) * dz)
                            P[ii, jj, bz + l, 2] += q * (m * V[p, 2] + (m * c20 + e02) * dx + (m * c21 + e12) * dy + a22 * dz)


@njit(parallel=True, fastmath=True)
def _blur(M, B):
    """B = M averaged over 3 x 3 x 3 nodes with the weights 1 2 1 along every axis."""
    nx, ny, nz = M.shape
    for i in prange(nx):
        a, c = (i - 1) % nx, (i + 1) % nx
        t = np.empty((ny, nz), np.float32)
        for j in range(ny):
            for l in range(nz):
                t[j, l] = .25 * M[a, j, l] + .5 * M[i, j, l] + .25 * M[c, j, l]
        for j in range(ny):
            b, d = (j - 1) % ny, (j + 1) % ny
            p = .25 * (t[b, 0] + t[d, 0]) + .5 * t[j, 0]
            q = p
            for l in range(nz):
                e = l + 1 if l + 1 < nz else l
                n = .25 * (t[b, e] + t[d, e]) + .5 * t[j, e]
                B[i, j, l] = .25 * p + .5 * q + .25 * n
                p, q = q, n


@njit(parallel=True, fastmath=True)
def _surface(B, M, P, dt, sigma, floor, most):
    """Surface tension: add the acceleration div T / density to the grid velocities, at most `most`, with the stress
    T = sigma (|g| 1 - g g / |g|) of the gradient g of the smooth density B (Lafaurie et al. 1994)."""
    nx, ny, nz = B.shape
    for h in prange(nx // SLAB):
        T = np.empty((3, ny, nz, 6), np.float32)                          # the stress in the last three planes
        for p in range(h * SLAB - 1, (h + 1) * SLAB + 1):
            i, t = p % nx, T[p % 3]
            a, c = (i - 1) % nx, (i + 1) % nx
            for j in range(ny):
                b, d = (j - 1) % ny, (j + 1) % ny
                for l in range(nz):
                    e, f = max(l - 1, 0), min(l + 1, nz - 1)
                    x, y, z = .5 * (B[c, j, l] - B[a, j, l]), .5 * (B[i, d, l] - B[i, b, l]), .5 * (B[i, j, f] - B[i, j, e])
                    if l < floor[i, j] + 2:
                        x = y = z = np.float32(0)                         # no surface against the floor
                    g = np.sqrt(x * x + y * y + z * z) + np.float32(1e-6)
                    t[j, l, 0], t[j, l, 1], t[j, l, 2] = sigma * (g - x * x / g), sigma * (g - y * y / g), sigma * (g - z * z / g)
                    t[j, l, 3], t[j, l, 4], t[j, l, 5] = -sigma * x * y / g, -sigma * x * z / g, -sigma * y * z / g
            if p < h * SLAB + 1:
                continue
            i, u, v, w = (p - 1) % nx, T[(p - 2) % 3], T[(p - 1) % 3], T[p % 3]
            for j in range(ny):
                b, d = (j - 1) % ny, (j + 1) % ny
                for l in range(1, nz - 1):
                    if M[i, j, l] > 0:
                        q = .5 / max(B[i, j, l], np.float32(.35))
                        x = q * (w[j, l, 0] - u[j, l, 0] + v[d, l, 3] - v[b, l, 3] + v[j, l + 1, 4] - v[j, l - 1, 4])
                        y = q * (w[j, l, 3] - u[j, l, 3] + v[d, l, 1] - v[b, l, 1] + v[j, l + 1, 5] - v[j, l - 1, 5])
                        z = q * (w[j, l, 4] - u[j, l, 4] + v[d, l, 5] - v[b, l, 5] + v[j, l + 1, 2] - v[j, l - 1, 2])
                        n = dt * min(1, most / (np.sqrt(x * x + y * y + z * z) + np.float32(1e-9)))
                        P[i, j, l, 0] += n * x
                        P[i, j, l, 1] += n * y
                        P[i, j, l, 2] += n * z


@njit(parallel=True, fastmath=True)
def _grid(M, P, dt, g, vmax, floor):
    """Grid momentum P becomes velocity; gravity, and no flow into the ground (along its normal) or out of the top."""
    nx, ny, nz = M.shape
    for i in prange(nx):
        for j in range(ny):
            a, b = -.5 * (floor[(i + 1) % nx, j] - floor[i - 1, j]), -.5 * (floor[i, (j + 1) % ny] - floor[i, j - 1])
            c = 1 / np.sqrt(a * a + b * b + 1)
            a, b, bottom = a * c, b * c, floor[i, j] + 1
            for l in range(nz):
                if M[i, j, l] > 0:
                    for k in range(3):
                        P[i, j, l, k] = min(max(P[i, j, l, k] / M[i, j, l], -vmax), vmax)
                    P[i, j, l, 2] -= dt * g
                    if l < bottom:
                        q = a * P[i, j, l, 0] + b * P[i, j, l, 1] + c * P[i, j, l, 2]
                        if q < 0:
                            P[i, j, l, 0] -= q * a
                            P[i, j, l, 1] -= q * b
                            P[i, j, l, 2] -= q * c
                    elif l > nz - 4:
                        P[i, j, l, 2] = min(P[i, j, l, 2], 0)


@njit(parallel=True, fastmath=True)
def _gather(X, V, C, P, dt, floor):
    nx, ny, nz = P.shape[:3]
    for p in prange(X.shape[0]):
        bx, by, bz = int(X[p, 0] + .5) - 1, int(X[p, 1] + .5) - 1, int(X[p, 2] + .5) - 1
        fx, fy, fz = X[p, 0] - bx, X[p, 1] - by, X[p, 2] - bz
        wx = (.5 * (1.5 - fx) ** 2, .75 - (fx - 1) ** 2, .5 * (fx - .5) ** 2)
        wy = (.5 * (1.5 - fy) ** 2, .75 - (fy - 1) ** 2, .5 * (fy - .5) ** 2)
        wz = (.5 * (1.5 - fz) ** 2, .75 - (fz - 1) ** 2, .5 * (fz - .5) ** 2)
        u0 = u1 = u2 = np.float32(0)
        b00 = b01 = b02 = b10 = b11 = b12 = b20 = b21 = b22 = np.float32(0)
        for i in range(3):
            ii, dx = (bx + i) % nx, i - fx
            for j in range(3):
                jj, dy, v = (by + j) % ny, j - fy, wx[i] * wy[j]
                for l in range(3):
                    q, dz = v * wz[l], l - fz
                    a, b, c = q * P[ii, jj, bz + l, 0], q * P[ii, jj, bz + l, 1], q * P[ii, jj, bz + l, 2]
                    u0 += a; u1 += b; u2 += c
                    b00 += a * dx; b01 += a * dy; b02 += a * dz
                    b10 += b * dx; b11 += b * dy; b12 += b * dz
                    b20 += c * dx; b21 += c * dy; b22 += c * dz
        V[p, 0], V[p, 1], V[p, 2] = u0, u1, u2
        C[p, 0], C[p, 1], C[p, 2], C[p, 3], C[p, 4], C[p, 5], C[p, 6], C[p, 7], C[p, 8] = 4 * b00, 4 * b01, 4 * b02, 4 * b10, 4 * b11, 4 * b12, 4 * b20, 4 * b21, 4 * b22
        X[p, 0] = (X[p, 0] + dt * u0) % nx
        X[p, 1] = (X[p, 1] + dt * u1) % ny
        X[p, 2] = min(max(X[p, 2] + dt * u2, floor[int(X[p, 0]) % nx, int(X[p, 1]) % ny]), np.float32(nz - 3.))
        if X[p, 0] >= nx:
            X[p, 0] = 0
        if X[p, 1] >= ny:
            X[p, 1] = 0


class Liquid:
    def __init__(self, shape, per_cell=8, K=16., gamma=3., cohesion=.02, visc=.01, gravity=.25, surface=0., floor=None):
        self.shape, self.m = shape, np.float32(1 / per_cell)
        self.K, self.gamma, self.cohesion, self.visc, self.g = np.float32(K), np.float32(gamma), np.float32(cohesion), np.float32(visc), np.float32(gravity)
        self.M, self.P = np.zeros(shape, np.float32), np.zeros((*shape, 3), np.float32)
        self.X, self.V, self.C = np.zeros((0, 3), np.float32), np.zeros((0, 3), np.float32), np.zeros((0, 9), np.float32)
        self.surface, self.time = np.float32(surface), 0.
        self.floor = np.full(shape[:2], 2., np.float32) if floor is None else np.maximum(floor, 2).astype(np.float32)
        if surface:
            self.B = np.zeros(shape, np.float32)

    def add(self, X, V):
        X = X.astype(np.float32)
        X[:, 0] %= self.shape[0]
        X[:, 1] %= self.shape[1]
        self.X, self.V = np.concatenate([self.X, X]), np.concatenate([self.V, np.broadcast_to(np.asarray(V, np.float32), X.shape)])
        self.C = np.concatenate([self.C, np.zeros((len(X), 9), np.float32)])
        self._sort()

    def _sort(self):
        nx, ny, nz = self.shape
        k = np.argsort((self.X[:, 0].astype(np.int32) * ny + self.X[:, 1].astype(np.int32)) * nz + self.X[:, 2].astype(np.int32), kind="stable")
        self.X = self.X[k]
        self.V = self.V[k]
        self.C = self.C[k]
        self.order = np.empty(len(self.X), np.int32)
        self.steps = 0

    def advance(self, duration, cfl=.45):
        end = self.time + duration
        s = self.shape[0] // SLAB
        count, start = np.zeros((get_num_threads() * 2, s), np.int64), np.zeros(s + 1, np.int64)
        while self.time < end - 1e-6:
            v = float(np.abs(self.V[::7]).max()) if len(self.V) else 1.
            if self.steps >= 25:
                self._sort()
            _order(self.X, self.shape[0], count, start, self.order)
            _mass(self.X, self.order, start, self.M, self.m)
            r = max(1., float(self.M.max()))
            dt = np.float32(min(cfl / (np.sqrt(float(self.K * self.gamma) * r ** float(self.gamma - 1)) + v), end - self.time))
            _momentum(self.X, self.V, self.C, self.order, start, self.M, self.P, self.m, dt, self.K, self.gamma, self.cohesion, self.visc)
            _grid(self.M, self.P, dt, self.g, np.float32(12), self.floor)
            if self.surface:
                _blur(self.M, self.B)
                _surface(self.B, self.M, self.P, dt, self.surface, self.floor, np.float32(6))
            _gather(self.X, self.V, self.C, self.P, dt, self.floor)
            self.time += float(dt)
            self.steps += 1
