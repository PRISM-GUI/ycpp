# Sphinx configuration for the Read the Docs site: docs/index.md and the pages it lists, written in
# Markdown and read by MyST. No C++ is built here.
import pathlib
import re

project = "ycpp"
author = "Alexis Jeandet"
copyright = "2026, Alexis Jeandet"

extensions = ["myst_parser", "sphinx_copybutton"]
myst_enable_extensions = ["html_image", "colon_fence", "deflist"]
myst_heading_anchors = 3

source_suffix = {".md": "markdown"}
root_doc = "index"
exclude_patterns = ["_build", "superpowers"]
suppress_warnings = ["myst.header", "misc.highlighting_failure"]

html_theme = "furo"
html_title = "ycpp"
html_theme_options = {
    "source_repository": "https://github.com/PRISM-GUI/ycpp/",
    "source_branch": "main",
    "source_directory": "docs/",
}

# Pages link to code with paths that work on GitHub (../../include/...). Outside docs/ Sphinx has
# nothing to serve, so those links go to the file on GitHub instead.
REPO = pathlib.Path(__file__).resolve().parent.parent
DOCS = REPO / "docs"
GITHUB = "https://github.com/PRISM-GUI/ycpp/blob/main/"
LINK = re.compile(r'(\]\(|src=")([^)"#\s]+)')


def _to_github(app, docname, source):
    here = (DOCS / docname).parent

    def swap(m):
        target = m.group(2)
        if "://" in target or target.startswith(("mailto:", "/")):
            return m.group(0)
        path = (here / target).resolve()
        if path.is_relative_to(DOCS) or not path.is_relative_to(REPO):
            return m.group(0)
        return m.group(1) + GITHUB + path.relative_to(REPO).as_posix()

    source[0] = LINK.sub(swap, source[0])


def setup(app):
    app.connect("source-read", _to_github)
