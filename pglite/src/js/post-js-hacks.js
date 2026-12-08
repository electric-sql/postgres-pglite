Module['setFS'] = function(newFS) {
  FS = newFS;
  Module['FS'] = newFS;
};
// NODEFS lists a directory without its "." and ".." entries (MEMFS has
// them, and so does readdir() on a real system). pg_ls_dir() with
// include_dot_dirs relies on them; everything else skips them anyway.
if (typeof NODEFS !== 'undefined' && NODEFS.node_ops) {
  const nodefsReaddir = NODEFS.node_ops.readdir;
  NODEFS.node_ops.readdir = function(node) {
    const entries = nodefsReaddir(node);
    return entries.includes('.') ? entries : ['.', '..'].concat(entries);
  };
}
