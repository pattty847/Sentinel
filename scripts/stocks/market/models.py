from dataclasses import dataclass

@dataclass(frozen=True)
class MarketBar:
    t: int
    o: float
    h: float
    l: float
    c: float
    v: int
