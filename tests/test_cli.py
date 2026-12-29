from pathlib import Path
import subprocess
import tomllib


def test_cli_version() -> None:
    project = Path(__file__).resolve().parents[1] / 'pyproject.toml'
    version = tomllib.loads(project.read_text(encoding='utf-8'))['project']['version']
    for flag in ('--version', '-v'):
        assert subprocess.check_output(['mkt', flag], text=True).strip() == f'mkt {version}'


def test_mktpack_launcher(tmp_path: Path) -> None:
    assert subprocess.check_output(['mktpack', '--version']) == subprocess.check_output(['mkt', '--version'])
    root = tmp_path / '中文 空格'
    subprocess.run(['mktpack', 'skill', '--install', str(root)], check=True)
    assert (root / 'mktpack' / 'SKILL.md').is_file()

    direct = subprocess.run(['mkt', '--invalid-option'], capture_output=True)
    forwarded = subprocess.run(['mktpack', '--invalid-option'], capture_output=True)
    assert forwarded.returncode == direct.returncode != 0
    assert b'--invalid-option' in forwarded.stderr
