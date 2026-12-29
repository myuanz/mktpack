from decimal import Decimal, localcontext
import pyarrow as pa
import pytest
from mktpack import raw


def test_exact_roundtrip(tmp_path):
    table = pa.table({"time": pa.array([1, 1, 3], type=pa.timestamp("ms", tz="UTC")), "funding_rate": pa.array([Decimal("-.000001"), Decimal(".234567"), Decimal("0")]), "symbol": ["BTCUSDT"] * 3})
    path = tmp_path / "funding.mkp"
    raw.write(path, table)
    restored = raw.read(path)
    header = raw.info(path)
    assert header["symbol"] == "BTCUSDT" and "metadata" not in header
    assert restored["time"].equals(table["time"])
    assert restored["funding_rate"].type == pa.float64()
    assert restored["funding_rate"].to_pylist() == [-0.000001, 0.234567, 0.0]
    assert restored["symbol"].type == pa.dictionary(pa.int32(), pa.string())
    assert restored["symbol"].to_pylist() == ["BTCUSDT"] * 3
    # 验证含 dictionary symbol 与 float64 列的表可直接再次写入
    rewritten = tmp_path / "funding2.mkp"
    raw.write(rewritten, restored)
    assert raw.read(rewritten).equals(restored)


def test_dsl_edition(tmp_path):
    path = tmp_path / "edition.mkp"
    table = pa.table({"time": [1, 2], "x": [3, 4]})
    raw.write(path, table)
    program = raw.info(path)["program"]
    assert program["source"] == "edition!(2026)"
    assert program["defaults"].splitlines()[0] == "edition!(2026)"
    for source in ("", "x {return x}", "\nedition!(2026)", "// comment\nedition!(2026)", "edition!(2026) x {return x}"):
        with pytest.raises(RuntimeError, match="第一行"):
            raw.write(path, table, program=source)
    with pytest.raises(RuntimeError, match="不支持的 DSL 版本.*2027"):
        raw.write(path, table, program="edition!(2027)\nx {return x}")
    with pytest.raises(RuntimeError, match="2:1"):
        raw.write(path, table, program="edition!(2026)\r\n!")


def test_custom_dsl_rewrite_and_merge(tmp_path):
    from mktpack import _native

    source = "edition!(2026)\nhigh {return high} low {return low}"
    table = pa.table({"time": [1, 2], "open": [10, 20], "close": [10, 20],
                      "high": [10, 19], "low": [11, 20]})
    first, second, target = (tmp_path / name for name in ("a.mkp", "b.mkp", "out.mkp"))
    raw.write(first, table, program=source)
    raw.write(second, raw.read(first).slice(1))
    assert raw.info(second)["program"]["source"] == source
    assert "metadata" not in raw.info(second)
    _native.merge([str(first), str(second)], str(target))
    assert raw.info(target)["program"]["source"] == source
    assert raw.read(target)["high"].to_pylist() == [10, 19, 19]
    assert raw.read(target)["low"].to_pylist() == [11, 20, 20]

    before = target.read_bytes()
    valid = table.set_column(3, "high", pa.array([10, 20])).set_column(4, "low", pa.array([10, 20]))
    for other in (source + "\n", "edition!(2026)\nhigh {return high-high'} low {return low}", None):
        raw.write(second, valid, program=other)
        with pytest.raises(RuntimeError, match="不同 DSL"):
            _native.merge([str(first), str(second)], str(target))
        assert target.read_bytes() == before


def test_custom_dsl_external_parameters(tmp_path):
    source = "edition!(2026)\nx {return x - @offset}"
    data = pa.table({"time": [1, 2], "x": [Decimal("1.00"), Decimal("2.30")]})
    path = tmp_path / "external.mkp"
    raw.write(path, data, program=source, parameters={"x": {"offset": 4}})
    restored = raw.read(path)
    raw.write(path, restored)
    header = raw.info(path)
    x = next(c for c in header["columns"] if c["name"] == "x")
    assert header["program"]["source"] == source and "metadata" not in header
    assert x["parameters"] == {"offset": 4} and x["scale"] == 2
    assert raw.read(path).equals(restored)
    raw.write(path, restored, program="edition!(2026)\nx {return x}")
    assert raw.info(path)["program"]["source"] == "edition!(2026)\nx {return x}"


def test_search_budget(tmp_path):
    path = tmp_path / "budget.mkp"
    source = "edition!(2026)\nx {return minimize!(x, x-p, x-q)}"
    x = [(i + 1) ** 3 for i in range(4096)]
    # p 在四段样本上完全命中，q 在全块只失配四行
    p = [v if i % 1280 < 256 else 0 for i, v in enumerate(x)]
    q = [v if i % 1280 else 0 for i, v in enumerate(x)]
    table = pa.table({"time": range(len(x)), "x": x, "p": p, "q": q})
    raw.write(path, table, program=source)
    default = path.read_bytes()
    restored = raw.read(path)
    for index, budget in enumerate(("fast", "balanced", "exhaustive")):
        raw.write(path, restored, budget=budget)
        header = raw.info(path)
        assert header["program"]["source"] == source
        assert next(c for c in header["columns"] if c["name"] == "x")["candidates"] == [index]
        assert raw.read(path).equals(restored)
        if budget == "balanced":
            assert path.read_bytes() == default
    with pytest.raises(ValueError, match="budget"):
        raw.write(path, table, budget="unknown")


def test_explicit_metadata(tmp_path):
    table = pa.table({"time": [1], "symbol": ["CU2610"]})
    path = tmp_path / "note.mkp"
    raw.write(path, table, metadata={})
    assert "metadata" not in raw.info(path)
    note = {"correction": {"row": 0, "reason": "时间修订"}}
    raw.write(path, table, metadata=note)
    assert raw.info(path)["metadata"] == note
    assert raw.read(path)["symbol"].to_pylist() == ["CU2610"]


def test_sliced_chunks_preserve_exact_values(tmp_path):
    clock = pa.array([-1000, 0, 2000, 5000], type=pa.timestamp("us", tz="Asia/Shanghai"))
    prices = pa.array([None, Decimal("-12345.67"), Decimal("0.01"), Decimal("98765.43")],
                      type=pa.decimal128(7, 2))
    contracts = pa.array(["OTHER", "CU2610", "CU2610", "CU2610"], type=pa.large_string())
    table = pa.table({
        "time": pa.chunked_array([clock.slice(1, 2), clock.slice(3)]),
        "price": pa.chunked_array([prices.slice(1, 1), prices.slice(2)]),
        "quantity": pa.array([0, 2**31, 2**32-1], type=pa.uint32()),
        "symbol": pa.chunked_array([contracts.slice(1, 2), contracts.slice(3)]),
    })
    path = tmp_path / "chunks.mkp"
    with localcontext() as context:
        context.prec = 3
        raw.write(path, table)
    restored = raw.read(path)
    assert restored["price"].to_pylist() == [-12345.67, 0.01, 98765.43]
    assert restored["time"].type == pa.timestamp("ms", tz="UTC")
    assert restored["time"].cast(pa.int64()).to_pylist() == [0, 2, 5]
    assert restored["quantity"].to_pylist() == [0, 2**31, 2**32-1]
    assert restored["symbol"].to_pylist() == ["CU2610"]*3


def test_symbol_must_be_constant_across_chunks(tmp_path):
    table = pa.table({"time": [0, 1], "symbol": pa.chunked_array([["CU2610"], ["CU2611"]])})
    with pytest.raises(ValueError):
        raw.write(tmp_path / "symbols.mkp", table)


def test_numeric_strings_and_floats(tmp_path):
    table = pa.table({
        "time": [1, 2],
        "text": pa.chunked_array([["1e2"], ["-0.000210"]]),
        "real": [0.1, -2.75],
    })
    path = tmp_path / "values.mkp"
    raw.write(path, table)
    cols = {c["name"]: c for c in raw.info(path)["columns"]}
    assert cols["text"]["scale"] == 6 and cols["text"]["type"] == "real"
    restored = raw.read(path)
    assert restored["text"].to_pylist() == [100.0, -0.00021]
    assert restored["real"].to_pylist() == [0.1, -2.75]


def test_timestamp_rejects_submillisecond_precision(tmp_path):
    table = pa.table({"time": pa.array([1001], type=pa.timestamp("us"))})
    with pytest.raises(ValueError):
        raw.write(tmp_path / "clock.mkp", table)


def test_schema_rescale(tmp_path):
    path = tmp_path / "data.mkp"
    table = pa.table({"time": [1], "value": [Decimal("1.23")]})
    raw.write(path, table, schema={"time": {"type": "timestamp", "scale": 0}, "value": {"type": "decimal", "scale": 4}})
    cols = {c["name"]: c for c in raw.info(path)["columns"]}
    assert cols["value"]["type"] == "real" and cols["value"]["scale"] == 4
    assert raw.read(path)["value"][0].as_py() == 1.23
    with pytest.raises(ValueError):
        raw.write(path, table, schema={"time": {"type": "timestamp", "scale": 0}, "value": {"type": "real", "scale": 1}})

    value = Decimal("12345678901234.120000000000000")
    table = pa.table({"time": [1], "value": pa.array([value], type=pa.decimal128(30, 15))})
    raw.write(path, table, schema={"time": {"type": "timestamp"}, "value": {"type": "real", "scale": 2}})
    assert raw.read(path)["value"][0].as_py() == 12345678901234.12


def test_partial_schema(tmp_path):
    path = tmp_path / "partial.mkp"
    table = pa.table({
        "time": pa.array([1, 2], type=pa.timestamp("ms", tz="UTC")),
        "price": [Decimal("1.2300"), Decimal("2.3400")],
        "base": [1, 2], "volume": [3, 4], "rate": [0.1, 0.2], "mark": [5, 6],
    })
    schema = {
        "price": {"scale_group": "book"}, "base": {"scale_group": "book"},
        "rate": {"scale": 3}, "mark": {"type": "decimal"},
    }
    raw.write(path, table, schema=schema, program="edition!(2026)\nprice {return price - base}")
    header = raw.info(path)
    columns = {c["name"]: c for c in header["columns"]}
    for name in ("price", "base"):
        assert columns[name]["scale_group"] == "book"
        assert columns[name]["type"] == "real" and columns[name]["scale"] == 4
    assert columns["volume"]["type"] == "integer" and columns["time"]["type"] == "timestamp"
    assert columns["rate"]["type"] == "real" and columns["rate"]["scale"] == 3
    assert columns["mark"]["type"] == "real" and columns["mark"]["scale"] == 0
    restored = raw.read(path)
    assert restored["price"].to_pylist() == [1.23, 2.34]
    assert restored["base"].to_pylist() == [1.0, 2.0]
    raw.write(path, restored)
    assert raw.info(path) == header
    with pytest.raises(KeyError, match="unknown"):
        raw.write(path, table, schema={"unknown": {"scale": 2}})


def test_mixed_ohlc_scales(tmp_path):
    path = tmp_path / "mixed.mkp"
    table = pa.table({
        "time": [0, 1], "open": [1, 2], "high": [Decimal("2.5"), Decimal("3.5")],
        "low": [0, 1], "close": [2, 3], "volume": [3, 7],
    })
    raw.write(path, table)
    restored = raw.read(path)
    for name in ["open", "high", "low", "close"]:
        assert restored[name].equals(table[name].cast(pa.float64()))
    assert restored["volume"].equals(table["volume"])


def test_empty_and_int64_bounds(tmp_path):
    path = tmp_path / "bounds.mkp"
    table = pa.table({"time": pa.array([0, 1], type=pa.timestamp("ms", tz="UTC")), "value": pa.array([-(2**63), 2**63-1], type=pa.int64())})
    raw.write(path, table)
    assert raw.read(path).equals(table)
    raw.write(path, table.slice(0, 0))
    assert raw.read(path).equals(table.slice(0, 0))


def test_lossy_ratio_and_repeated_merge(tmp_path):
    from mktpack import _native

    table = pa.table({
        "time": pa.array([0, 1, 2, 3, 4], type=pa.timestamp("ms", tz="UTC")),
        "volume": pa.array([Decimal(v) for v in ["0.000", "1.000", "0.001", "1.000", "1.000"]]),
        "taker_buy_volume": pa.array([Decimal(v) for v in ["0.0000000", "0.3334000", "0.0003334", "0.0005000", "1.0000000"]]),
    })
    lossless = tmp_path / "exact.mkp"
    path = tmp_path / "lossy.mkp"
    raw.write(lossless, table)
    assert raw.read(lossless)["taker_buy_volume"].to_pylist() == [0.0, 0.3334, 0.0003334, 0.0005, 1.0]
    raw.write(path, table, lossy_taker=True)
    restored = raw.read(path)
    assert restored["taker_buy_volume"].to_pylist() == [0.0, 0.333, 0.000333, 0.001, 1.0]
    assert restored["volume"].to_pylist() == [0.0, 1.0, 0.001, 1.0, 1.0]
    assert raw.info(lossless)["version"] == 1
    assert raw.info(path)["version"] == 1
    header = raw.info(path)
    assert "metadata" not in header
    buy = next(c for c in header["columns"] if c["name"] == "taker_buy_volume")
    assert buy["layout"] == "ratio_1000" and buy["reference"] == "volume"
    for i in range(3):
        merged = tmp_path / f"merged-{i}.mkp"
        _native.merge([str(path)], str(merged))
        assert raw.read(merged).equals(restored)
        path = merged
    empty = tmp_path / "empty.mkp"
    raw.write(empty, table.slice(0, 0), lossy_taker=True)
    assert raw.read(empty).num_rows == 0


def test_lossy_merge_different_scales(tmp_path):
    from mktpack import _native

    paths = []
    for i, (volume, buy, lossy) in enumerate([
        ("1.00", ".3334", True),
        (".001", ".0003334", False),
    ]):
        path = tmp_path / f"part-{i}.mkp"
        raw.write(path, pa.table({"time": [i], "volume": [Decimal(volume)],
                                 "taker_buy_volume": [Decimal(buy)]}), lossy_taker=lossy)
        paths.append(str(path))
    for sources in [paths, paths[::-1]]:
        merged = tmp_path / "merged.mkp"
        _native.merge(sources, str(merged))
        restored = raw.read(merged)
        assert restored["volume"].to_pylist() == [1.0, 0.001]
        assert restored["taker_buy_volume"].to_pylist() == [0.333, 0.000333]
        rewritten = tmp_path / "rewritten.mkp"
        _native.merge([str(merged)], str(rewritten))
        assert raw.read(rewritten).equals(restored)
