# LRdb

A small log-structured key-value store in C++20: skip-list memtable, WAL, SSTables,
background flush, and compaction.

## Build & Run

```sh
cmake -B build
cmake --build build
./build/lrdb
```

## Test

```sh
ctest --test-dir build --output-on-failure
```

## API

```sh
curl -X POST localhost:8080/put -d '{"key":"hello","value":"world"}'
curl 'localhost:8080/get?key=hello'
```

Data is stored in `wal.log` and `*.sst` files in the working directory.
