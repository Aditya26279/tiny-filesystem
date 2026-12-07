# TinyFS

TinyFS is a Linux course project using the high-level FUSE 3 C API. Each process serves one initially empty root directory. Files live in RAM until deletion or unmount. The initial version supports regular files only. Persistence, subdirectories, symlinks and multithreading are outside its scope.

## Build and mount

On Debian or Ubuntu with FUSE enabled and an accessible `/dev/fuse`, run these commands from the project directory as your normal user. Python 3 runs the byte-level smoke checks.

```sh
sudo apt update
sudo apt install build-essential pkg-config libfuse3-dev fuse3 python3 util-linux
make
mkdir mountpoint
./tinyfs -f mountpoint
```

Use a fresh, empty mount directory. The last command stays in the foreground. In a second terminal in the same project directory, try the following.

```sh
ls -la mountpoint
touch mountpoint/empty
printf 'hello' > mountpoint/hello.txt
cat mountpoint/hello.txt
printf '\n'
cp mountpoint/hello.txt mountpoint/copy
ls -l mountpoint
rm mountpoint/copy
fusermount3 -u mountpoint
rmdir mountpoint
```

## Capacity

Each mount allows 64 MiB of file contents in total and up to 4,096 file entries. Growth or creation beyond these limits returns `ENOSPC`. An unlinked file with an open handle still counts toward both limits. Use `df -h mountpoint` and `df -i mountpoint` to inspect capacity.

## Run the smoke test

```sh
make test
```

This builds TinyFS, starts it on a temporary mountpoint and checks directory contents, empty creation, binary copying, offset I/O, EOF, truncate in both directions, error returns and deletion. An exit trap unmounts the filesystem, reaps the process and removes the temporary directory on success or failure. Run `bash smoke-test.sh` to repeat the checks against an existing build.

## How the pieces fit together

* **Names and metadata.** The file table is a linked list. Each entry holds a name, a byte buffer, a `struct stat` and an open-handle count. The root has its own metadata. Path lookup scans the list, and `readdir` emits the visible names. The kernel checks the reported permission bits through the `default_permissions` mount option.
* **Open files.** Creation adds an entry. Both creation and open save its address in the FUSE file handle so later requests can find it directly. Unlink removes its name immediately. If a handle is still open, the entry and its bytes survive until the final release. Shutdown frees the remaining table.
* **File contents.** A file's size counts bytes. Reads copy at most the bytes remaining from the requested offset. Writes validate the end offset before resizing, then copy only the requested range. Growing a buffer clears the new bytes, including gaps. A failed reallocation leaves the original pointer and size intact. Large gaps consume RAM because the buffer represents the whole file.
* **Request ordering.** TinyFS adds `-s` before entering `fuse_main`, including when started with `-f`. One callback runs at a time, so list traversal, handle counts and buffer resizing need no locks. The `-f` option controls foreground execution.

For `printf 'hello' > mountpoint/hello.txt`, the shell opens the destination for writing, creating it if missing or truncating an existing file. The write callback places five bytes at offset zero and updates the size and timestamps. When `cat` opens the file, reads can be served from the kernel cache or forwarded to TinyFS. The read callback copies the available bytes from the requested offset, and a read starting at EOF returns zero. The terminal receives `hello` without a trailing newline.
