// Linked into the JS glue of multi-process PGlite (build-pglite-multi.sh).
//
// The server is a position independent module (see wasm-ld-pie.sh): where
// its data, stack and functions go are imports. These are placeholders to
// satisfy the glue; process.ts gives every process its own values before it
// instantiates the module.
addToLibrary({
  __memory_base: "new WebAssembly.Global({value:'i32',mutable:false},0)",
  __table_base: "new WebAssembly.Global({value:'i32',mutable:false},1)",
  __stack_pointer: "new WebAssembly.Global({value:'i32',mutable:true},0)",
  __indirect_function_table: "new WebAssembly.Table({initial:1,element:'anyfunc'})",
  __heap_base: '0',
  __stack_low: '0',
  __stack_high: '0',
});
