"""Parser for unswbc .map files.

Format (deduced from the shipped maps):
  MAP W H / SYMMETRY s / MAP_NAME name
  TILE x y min_gap max_gap           (unlisted tiles never spawn)
  EDGE idx type portal_id            (type 0 empty, 1 kelp, 2 portal; unlisted = empty)
     idx = row * (W + 1) + col over 2H rows;
     even row r -> north edge of tile (col, r/2)
     odd row r  -> west edge of tile (col, (r-1)/2)
  DRAGON team len x0 y0 x1 y1 ...     (head first; team 0 = A, 1 = B)
"""
import os


class GameMap:
    def __init__(self, path):
        self.path = path
        self.file = os.path.basename(path)
        self.name = self.file
        self.symmetry = ""
        self.tiles = {}
        self.north = {}   # (x, y) -> (type, portal_id) for the tile's north edge
        self.west = {}
        self.dragons = []  # (team, [(x, y), ...])
        with open(path) as f:
            for line in f:
                p = line.split()
                if not p:
                    continue
                k = p[0]
                if k == "MAP":
                    self.w, self.h = int(p[1]), int(p[2])
                elif k == "SYMMETRY":
                    self.symmetry = p[1]
                elif k == "MAP_NAME":
                    self.name = " ".join(p[1:])
                elif k == "TILE":
                    self.tiles[(int(p[1]), int(p[2]))] = (int(p[3]), int(p[4]))
                elif k == "EDGE":
                    idx, t, pid = int(p[1]), int(p[2]), int(p[3])
                    r, c = divmod(idx, self.w + 1)
                    assert c < self.w and r < 2 * self.h, (path, idx)
                    if t == 0:
                        continue
                    if r % 2 == 0:
                        self.north[(c, r // 2)] = (t, pid)
                    else:
                        self.west[(c, (r - 1) // 2)] = (t, pid)
                elif k == "DRAGON":
                    team, n = int(p[1]), int(p[2])
                    xs = list(map(int, p[3:3 + 2 * n]))
                    self.dragons.append((team, list(zip(xs[0::2], xs[1::2]))))

    def gap(self, x, y):
        return self.tiles.get((x, y), (0, 0))

    def spawner(self, x, y):
        return self.gap(x, y)[1] > 0

    def edge(self, x, y, d):
        """Edge (type, pid) on side d ('N','E','S','W') of tile (x, y)."""
        W, H = self.w, self.h
        if d == "N":
            return self.north.get((x, y), (0, -1))
        if d == "S":
            return self.north.get((x, (y + 1) % H), (0, -1))
        if d == "W":
            return self.west.get((x, y), (0, -1))
        return self.west.get(((x + 1) % W, y), (0, -1))


def load_all(folder):
    return [GameMap(os.path.join(folder, f)) for f in sorted(os.listdir(folder)) if f.endswith(".map")]
