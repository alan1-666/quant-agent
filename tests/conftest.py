"""要连数据库的测试都从这里拿临时 schema：各用各的，互相看不见，测完删掉。"""

import os
import uuid
from contextlib import contextmanager

import pytest

from research.registry import store


@contextmanager
def temp_schema():
    """建一个空的 schema，给出带着它的连接串。表由用的人自己建。没设数据库就跳过这条测试。"""
    if "QUANT_DATABASE_URL" not in os.environ:
        pytest.skip("需要 Postgres：设置 QUANT_DATABASE_URL")
    base, schema = os.environ["QUANT_DATABASE_URL"], f"test_{uuid.uuid4().hex[:12]}"
    with store.connect(base) as c:
        c.execute(f"create schema {schema}")
    try:
        yield f"{base}{'&' if '?' in base else '?'}options=-csearch_path%3D{schema}"
    finally:
        with store.connect(base) as c:
            c.execute(f"drop schema {schema} cascade")


@pytest.fixture
def database_url():
    with temp_schema() as url:
        yield url
