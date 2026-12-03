"""Deterministic left-to-right topological layered layout for RPS audio graphs."""

from __future__ import annotations

from collections import defaultdict, deque


def compute_layered_layout(
    node_ids: list[str],
    edges: list[tuple[str, str]],
    x_spacing: float = 300.0,
    y_spacing: float = 165.0,
    node_types: dict[str, str] | None = None,
) -> dict[str, tuple[float, float]]:
    """Compute clean (x, y) scene positions via longest-path layering + barycenter ordering."""
    if not node_ids:
        return {}

    node_set = set(node_ids)
    preds: dict[str, list[str]] = defaultdict(list)
    succs: dict[str, list[str]] = defaultdict(list)
    indeg: dict[str, int] = {nid: 0 for nid in node_ids}

    for src, dst in edges:
        if src in node_set and dst in node_set and src != dst:
            succs[src].append(dst)
            preds[dst].append(src)
            indeg[dst] += 1

    # Kahn topological sort (deterministic alphabetical tie-break)
    queue = deque(sorted(nid for nid, deg in indeg.items() if deg == 0))
    order: list[str] = []
    while queue:
        u = queue.popleft()
        order.append(u)
        for v in sorted(succs[u]):
            indeg[v] -= 1
            if indeg[v] == 0:
                queue.append(v)

    # Append any remaining nodes (e.g. if user is mid-edit with a temporary cycle)
    seen = set(order)
    for nid in sorted(node_ids):
        if nid not in seen:
            order.append(nid)

    # Longest-path layer assignment
    layer: dict[str, int] = {nid: 0 for nid in order}
    for u in order:
        if preds[u]:
            layer[u] = max(layer[p] + 1 for p in preds[u])

    # Push pure Output nodes to the rightmost column for crisp left-to-right readability
    max_layer = max(layer.values(), default=0)
    if node_types and max_layer > 0:
        for nid in order:
            if node_types.get(nid) == "output" and not succs[nid]:
                layer[nid] = max(layer[nid], max_layer)

    # Group by column
    columns: dict[int, list[str]] = defaultdict(list)
    for nid in order:
        columns[layer[nid]].append(nid)

    # Barycenter ordering sweep left-to-right to minimize wire crossings
    y_rank: dict[str, float] = {}
    for col_idx in sorted(columns.keys()):
        col_nodes = columns[col_idx]
        if col_idx == 0:
            col_nodes.sort()
        else:
            def _bary(n: str) -> tuple[float, str]:
                ps = [y_rank[p] for p in preds[n] if p in y_rank]
                return (sum(ps) / len(ps) if ps else 0.0, n)

            col_nodes.sort(key=_bary)
        for row_idx, nid in enumerate(col_nodes):
            y_rank[nid] = float(row_idx)

    # Convert (col, row) to centered (x, y) coordinates
    positions: dict[str, tuple[float, float]] = {}
    for col_idx in sorted(columns.keys()):
        col_nodes = columns[col_idx]
        total_h = (len(col_nodes) - 1) * y_spacing
        y_start = -total_h * 0.5
        for row_idx, nid in enumerate(col_nodes):
            positions[nid] = (col_idx * x_spacing, y_start + row_idx * y_spacing)

    return positions
