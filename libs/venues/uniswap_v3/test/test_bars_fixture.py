"""C++ 的测试只和 bars.txt 比。改了研究侧的 bars.py，要由这里发现 bars.txt 旧了。"""

import gen_bars


def test_bars_txt_matches_bars_py():
    assert (gen_bars.HERE / "bars.txt").read_text().splitlines() == gen_bars.expected()
