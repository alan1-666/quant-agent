from decimal import Decimal as D

from research.poly.feed import Shard, make_shards


def snap(token, bid="0.40", ask="0.45"):
    return {
        "event_type": "book",
        "asset_id": token,
        "hash": "h",
        "bids": [{"price": bid, "size": "10"}],
        "asks": [{"price": ask, "size": "7"}],
    }


def changes(*items):
    return {
        "event_type": "price_change",
        "price_changes": [
            {
                "asset_id": t,
                "seq": seq,
                "epoch": "e",
                "side": "BUY",
                "price": "0.41",
                "size": size,
                "hash": "x",
            }
            for t, seq, size in items
        ],
    }


def test_snapshot_then_changes_rebuild_the_book_and_notify():
    seen = []
    shard = Shard(
        "s", ["a", "b"], on_change=lambda token, book: seen.append((token, book.best_bids(1)))
    )
    shard.handle(changes(("a", 1, "5")))  # 快照之前的增量：忽略
    assert shard.synced() == [] and seen == []
    shard.handle(snap("a"))
    shard.handle(changes(("a", 2, "5"), ("other-side", 9, "1"), ("b", 3, "1")))
    assert shard.synced() == ["a"]
    assert seen == [("a", [(D("0.40"), D("10"))]), ("a", [(D("0.41"), D("5"))])]
    assert shard.stats["snapshots"] == 1 and shard.stats["changes"] == 1


def test_sequence_gap_queues_a_resync_and_snapshot_recovers():
    shard = Shard("s", ["a"])
    shard.handle(snap("a"))
    shard.handle(changes(("a", 10, "5")))
    shard.handle(changes(("a", 12, "6")))
    assert shard.stats["gaps"] == 1 and shard.synced() == []
    assert shard._resync.get_nowait() == "a"
    shard.handle(changes(("a", 13, "7")))  # 作废期间的增量不再重复排队
    assert shard._resync.empty()
    shard.handle(snap("a", bid="0.30"))
    assert shard.synced() == ["a"] and shard.books["a"].best_bids(1) == [(D("0.30"), D("10"))]


def test_unknown_message_kinds_are_ignored():
    shard = Shard("s", ["a"])
    shard.handle({"event_type": "last_trade_price", "asset_id": "a"})
    shard.handle({"event_type": "book", "asset_id": "not-mine", "bids": [], "asks": []})
    assert shard.stats == {}


def test_added_tokens_go_through_resync_once():
    shard = Shard("s", ["a"])
    shard.add_tokens(["a", "b"])
    assert (
        shard.tokens == ["a", "b"] and shard._resync.get_nowait() == "b" and shard._resync.empty()
    )


def test_make_shards_covers_every_token_exactly_once():
    tokens = [str(i) for i in range(10)]
    shards = make_shards(tokens, 3)
    assert sorted(t for s in shards for t in s.tokens) == sorted(tokens)
    assert [len(s.tokens) for s in shards] == [4, 3, 3]


def test_reconcile_compares_only_when_hashes_match_and_resyncs_mismatches():
    from research.poly.collect import compare

    shard = Shard("s", ["same", "moved", "wrong", "cold"])
    for t in ("same", "moved", "wrong"):
        shard.handle(snap(t))
    shard.handle(changes(("same", 1, "5")))
    shard.books["same"].hash = "h"
    rest = {
        "same": {
            "hash": "h",
            "bids": [{"price": "0.40", "size": "10"}, {"price": "0.41", "size": "5"}],
            "asks": snap("x")["asks"],
        },
        "moved": {"hash": "newer", "bids": [], "asks": []},
        "wrong": {"hash": "h", "bids": [], "asks": []},
        "cold": {"hash": "h", "bids": [], "asks": []},
    }
    assert compare([shard], ["same", "moved", "wrong", "cold"], rest) == (2, 1, 1)
    assert shard._resync.get_nowait() == "wrong" and not shard.books["wrong"].synced
    assert shard.books["same"].synced and shard.books["moved"].synced


def test_only_tokens_used_by_some_combo_are_subscribed():
    from decimal import Decimal as D

    from research.poly.collect import combo_tokens
    from research.poly.engine import build_combos

    rows = [
        ("e1", "b", D(0), True, False),
        ("e1", "a", D(0), True, False),
        ("e2", "lonely", D(0), True, False),
    ]
    assert combo_tokens(build_combos(rows)) == ["a", "b"]
