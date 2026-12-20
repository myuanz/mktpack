# /// script
# requires-python = ">=3.12"
# ///
"""由 DerivedCoreProperties.txt 生成 DSL 标识符字符表。"""

import sys
from itertools import batched
from pathlib import Path


def boundaries(lines: list[str], name: str) -> list[int]:
    """返回区间的起点及不包含的终点，合并相邻区间。"""
    result: list[int] = []
    for line in lines:
        fields = line.partition("#")[0].split(";")
        if len(fields) != 2 or fields[1].strip() != name:
            continue
        lo, _, hi = fields[0].strip().partition("..")
        start, stop = max(int(lo, 16), 0x80), int(hi or lo, 16) + 1
        # 17.0.0 将两个零宽连接字符单列为 U+200C..U+200D。
        if start >= stop or start == 0x200C:
            continue
        if result and result[-1] == start:
            result[-1] = stop
        else:
            result.extend((start, stop))
    return result


def main(path: Path) -> None:
    """读取固定版本的 UCD 文件，将 C++ 字符表写至标准输出。"""
    lines = path.read_text(encoding="utf-8").splitlines()
    if lines[0] != "# DerivedCoreProperties-17.0.0.txt":
        raise SystemExit("需要 Unicode 17.0.0 的 DerivedCoreProperties.txt")
    print(
        "#pragma once\n"
        "\n"
        "// 数据来自 https://www.unicode.org/Public/17.0.0/ucd/DerivedCoreProperties.txt\n"
        "// 版权归 Unicode, Inc. 所有，许可见 LICENSE-UNICODE。\n"
        "// 由 tools/generate_unicode_xid.py 生成，区间为左闭右开。\n"
        "namespace mktpack::dsl::detail {"
    )
    for prop, name in (("XID_Start", "xid_start"), ("XID_Continue", "xid_continue")):
        print(f"inline constexpr char32_t {name}[] = {{")
        for row in batched(boundaries(lines, prop), 8):
            print("    " + ", ".join(f"0x{point:04X}" for point in row) + ",")
        print("};")
    print("}")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
