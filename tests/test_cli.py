from pathlib import Path
import subprocess
import tomllib


def test_cli_version() -> None:
    project = Path(__file__).resolve().parents[1] / 'pyproject.toml'
    version = tomllib.loads(project.read_text(encoding='utf-8'))['project']['version']
    for flag in ('--version', '-v'):
        assert subprocess.check_output(['mkt', flag], text=True).strip() == f'mkt {version}'
