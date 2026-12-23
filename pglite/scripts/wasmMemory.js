// PGlite is linked with -pthread, so that it can run in a shared WebAssembly.Memory.
// It never creates a thread, which lets it run in a plain memory just as well:
// the memory it is given (Module.wasmMemory) decides, here, before the runtime starts.
Module['preRun'] = [() => {
  var sharedMemory = !(wasmMemory.buffer instanceof ArrayBuffer);

  if (!sharedMemory) {
    // Nothing can wait on a plain memory, and there is no other thread to wait for.
    // In JS, Atomics.waitAsync throws: do without it, as where it does not exist.
    waitAsyncPolyfilled = true;
    // In wasm, memory.atomic.wait traps: this is the only thread and it cannot block,
    // which makes libc wait in a loop instead (as it does in the main thread of a browser).
    onPostCtors.push(() => ___set_thread_state(_pthread_self(), /*is_main=*/ 1, /*is_runtime=*/ 1, /*can_block=*/ 0));
  }

  // A side module imports the kind of memory it was linked for, a shared one.
  // Module.setSharedMemoryImport(binary, shared) returns it importing the kind there is.
  var setSharedMemoryImport = Module['setSharedMemoryImport'];
  if (setSharedMemoryImport) {
    var load = loadWebAssemblyModule;
    loadWebAssemblyModule = (binary, ...args) =>
      load(binary instanceof WebAssembly.Module ? binary : setSharedMemoryImport(binary, sharedMemory), ...args);
  }
}].concat(Module['preRun'] || []);
