"""Modules the scripts share. See TOOLING.md."""
import tempfile

# gnwmanager's probe passes files through /dev/shm in a folder with tempfile's own prefix,
# "tmp", which says nothing to whoever finds it there: other projects use the same PC.
tempfile.template = "dosat-"
