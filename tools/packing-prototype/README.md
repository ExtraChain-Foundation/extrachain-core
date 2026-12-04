# Storage packing prototype

A standalone prototype for stage 4 of the consensus plan: packed DFS storage as in Arweave, with
challenge proofs in the current DFS format (random 1 KiB blocks and their BLAKE3 paths). It does
not change node code. It uses `sources/utils/blake3_tree.cpp` of Core for the paths.

## Scheme

- A participant stores `packed = raw ^ entropy`. The entropy of a unit follows from the address of
  the participant, the DFS root, the unit index, and the parameters.
- A unit has `lanes` RandomX scratchpads of 2 MiB. One sequential chain of `programs` RandomX
  programs visits the lanes in turn. The seed of each program is the BLAKE2b hash of the registers
  after the previous program, as in `randomx_calculate_hash`. The entropy is the final state of all
  scratchpads.
- The RandomX key is fixed for the network. The fast mode needs the 2080 MiB dataset; the light
  mode needs the 256 MiB cache and is slower.
- A challenge selects `count` blocks from a random value, the address, and the root. The answer
  contains the packed blocks and their BLAKE3 paths. A verifier makes the entropy of each unit in
  the answer again, unpacks the blocks, and checks the paths to the DFS root.

The prototype uses the public VM methods of RandomX 1.2.1 in `virtual_machine.hpp`
(`initScratchpad`, `run`, `getScratchpad`, `getRegisterFile`). They are not part of the C API, so
the RandomX version is fixed.

## Build

Dependencies are not in the repository: RandomX 1.2.1 and BLAKE3 1.8.2 source folders.

```sh
cmake -S tools/packing-prototype -B build/packing -G Ninja \
  -DPACKING_RANDOMX_DIR=/path/to/RandomX-1.2.1 -DPACKING_BLAKE3_DIR=/path/to/BLAKE3-1.8.2
cmake --build build/packing
ctest --test-dir build/packing        # packing (light mode) and packing-fast (2 GiB dataset)
```

For Android, add `-DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake
-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29`.

## Commands

`packing-bench <command> [--name value]...`, with `--mode light|fast` and `--jit 1|0`:

| Command | Output |
| --- | --- |
| `vectors` | Hashes that must be equal on each platform |
| `program-time --programs N` | Time of one RandomX program |
| `coverage --lanes M --per-lane a,b,c` | Share of 64-byte lines that the chain did not change |
| `pack --lanes M --programs P --units U --threads T` | Pack and unpack time per unit and per GiB |
| `proof --lanes M --programs P --units U --count C` | Commit, prove, and verify time; the copy of another address fails |
| `answer --file F --mib N --count C` | Time to read the challenged blocks from a file that is not in the page cache |
| `attack --lanes M --programs P --count C --threads T` | Time to get raw blocks from another node and pack them again |
| `serve --port P` | A node that sends raw blocks, for `attack --host` |
