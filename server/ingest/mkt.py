"""
Mean Kinetic Temperature (MKT) calculator per USP <1079.2> / Haynes (1971).
Uses activation energy dH = 83.144 kJ/mol and R = 8.3144 J/(mol*K).
"""

import math
from typing import Iterable

DELTA_H_J_PER_MOL = 83144.0
R_J_PER_MOL_K = 8.3144
DH_OVER_R = DELTA_H_J_PER_MOL / R_J_PER_MOL_K  # 10000.0 K


def compute_mkt(temps_c: Iterable[float]) -> float:
    """Compute exact Mean Kinetic Temperature in deg C over a finite window."""
    exps = [math.exp(-DH_OVER_R / (t + 273.15)) for t in temps_c]
    if not exps:
        raise ValueError("Cannot compute MKT of empty series")
    mean_exp = sum(exps) / len(exps)
    if mean_exp <= 0.0:
        raise ValueError("Non-positive exponential mean")
    return (DH_OVER_R / (-math.log(mean_exp))) - 273.15


class RollingMKT:
    """Constant-memory EMA approximation of MKT.

    This is NOT used for judging. Records are judged with compute_mkt(), the
    exact form given in Section 2.7 of the report, because an exponential moving
    average never fully forgets an old sample and therefore cannot satisfy the
    "old samples must leave the window" requirement of Table 4.1.

    The class is kept as a demonstration of the constant-memory property and is
    exercised only by the unit test below.
    """

    def __init__(self, window: int = 1440) -> None:
        self.window = window
        self.alpha = 2.0 / (window + 1.0)
        self.acc = 0.0
        self.n = 0

    def update(self, temp_c: float) -> float:
        x = math.exp(-DH_OVER_R / (temp_c + 273.15))
        if self.n == 0:
            self.acc = x
        elif self.n < self.window:
            self.acc = (self.acc * self.n + x) / (self.n + 1)
        else:
            self.acc = self.acc + self.alpha * (x - self.acc)
        self.n += 1
        return (DH_OVER_R / (-math.log(self.acc))) - 273.15
