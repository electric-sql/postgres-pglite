// Appended to the JS glue of multi-process PGlite (build-pglite-multi.sh).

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

// getaddrinfo() of the glue does not resolve host names: it hands out a
// made-up address for every name and remembers which name it stands for.
// connect() gets that address; this gives the name back, for the frontend
// to connect to (see pgl_host_connect in process.ts).
Module['pglLookupAddr'] = function(addr) {
  try {
    return typeof DNS !== 'undefined' ? DNS.lookup_addr(addr) : null;
  } catch (e) {
    return null;
  }
};
