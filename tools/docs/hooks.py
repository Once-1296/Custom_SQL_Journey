"""MkDocs hooks (mkdocs.yml, `hooks:`): puts the benchmark charts (tools/docs/charts.py) where a
page says <!-- chart NAME -->."""

import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import charts  # noqa: E402

PLACEHOLDER = re.compile(r"^<!-- chart ([a-z0-9-]+) -->$", re.M)


def on_page_markdown(markdown, page, config, files):
    return PLACEHOLDER.sub(lambda match: charts.render(match.group(1)), markdown)
