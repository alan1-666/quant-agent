from decimal import Decimal as D

from research.poly.book import GAP, IGNORED, OK, Book

SNAP = {
    "hash": "h0",
    "bids": [{"price": "0.40", "size": "10"}, {"price": "0.41", "size": "5"}],
    "asks": [{"price": "0.45", "size": "7"}, {"price": "0.43", "size": "3"}],
}


def change(seq, side, price, size, epoch="e1", hash=None):
    return {
        "seq": seq,
        "epoch": epoch,
        "side": side,
        "price": price,
        "size": size,
        "hash": hash or f"h{seq}",
    }


def synced_book() -> Book:
    b = Book()
    b.reset(SNAP)
    return b


def test_changes_before_snapshot_are_ignored():
    b = Book()
    assert b.apply(change(5, "BUY", "0.42", "1")) == IGNORED
    assert not b.synced and b.bids == {}


def test_snapshot_then_changes_update_add_and_remove_levels():
    b = synced_book()
    assert b.best_bids(1) == [(D("0.41"), D("5"))] and b.best_asks(1) == [(D("0.43"), D("3"))]
    assert b.apply(change(100, "BUY", "0.42", "8")) == OK  # 新价位
    assert b.apply(change(101, "SELL", "0.43", "0")) == OK  # 价位消失
    assert b.apply(change(102, "BUY", "0.40", "2.5")) == OK  # 改数量
    assert b.apply(change(103, "SELL", "0.99", "0")) == OK  # 删一个本来就没有的价位，不报错
    assert b.best_bids(3) == [(D("0.42"), D("8")), (D("0.41"), D("5")), (D("0.40"), D("2.5"))]
    assert b.best_asks(3) == [(D("0.45"), D("7"))]
    assert (b.seq, b.hash) == (103, "h103")


def test_first_change_after_snapshot_sets_the_sequence_baseline():
    b = synced_book()
    assert b.apply(change(777, "BUY", "0.42", "1")) == OK and b.seq == 777


def test_duplicate_or_older_change_is_ignored_without_touching_the_book():
    b = synced_book()
    b.apply(change(10, "BUY", "0.42", "1"))
    assert b.apply(change(10, "BUY", "0.42", "99")) == IGNORED
    assert b.apply(change(9, "BUY", "0.42", "99")) == IGNORED
    assert b.bids[D("0.42")] == D("1") and b.synced


def test_sequence_jump_invalidates_the_book_until_next_snapshot():
    b = synced_book()
    b.apply(change(10, "BUY", "0.42", "1"))
    assert b.apply(change(12, "BUY", "0.42", "2")) == GAP
    assert not b.synced and b.bids[D("0.42")] == D("1")  # 跳号的那条不应用
    assert b.apply(change(13, "BUY", "0.42", "3")) == IGNORED
    b.reset(SNAP)
    assert b.synced and b.seq is None and D("0.42") not in b.bids
    assert b.apply(change(50, "BUY", "0.42", "4")) == OK


def test_epoch_change_is_a_gap_even_if_sequence_continues():
    b = synced_book()
    b.apply(change(10, "BUY", "0.42", "1"))
    assert b.apply(change(11, "BUY", "0.42", "2", epoch="e2")) == GAP


def test_same_levels_compares_numerically_not_textually():
    b = synced_book()
    assert b.same_levels(
        {
            "bids": [{"price": "0.4", "size": "10.0"}, {"price": "0.41", "size": "5"}],
            "asks": SNAP["asks"],
        }
    )
    assert not b.same_levels({"bids": SNAP["bids"], "asks": []})
