import os

from research.registry import store
from tests.conftest import temp_schema


def test_package_imports():
    import research

    assert research.__doc__


def test_a_temp_schema_keeps_the_url_and_cleans_up(monkeypatch, database_url):
    """连接串自己带着参数时也要能用；测完不留东西。"""
    base = os.environ["QUANT_DATABASE_URL"]
    monkeypatch.setenv(
        "QUANT_DATABASE_URL", base + ("&" if "?" in base else "?") + "connect_timeout=7"
    )
    with temp_schema() as url:
        with store.connect(url) as conn:
            schema = conn.execute("select current_schema() as s").fetchone()["s"]
            assert (
                schema.startswith("test_") and conn.info.get_parameters()["connect_timeout"] == "7"
            )
    with store.connect(database_url) as conn:
        assert conn.execute("select to_regnamespace(%s) as s", (schema,)).fetchone()["s"] is None
