# APFS container fixture

`container.img.xz` is a 1 MiB APFS container with one empty, unencrypted volume named `tsk`. The pool layer's unit tests (`unit_tests/pool/`, `apfs_is_still_detected`) use it to check that pool autodetection still finds an APFS container as APFS now that it also tries LVM (#66). `make check` unpacks it into `unit_tests/pool/apfs/`.

It was made once, on 2026-12-01, with `mkapfs` from Debian trixie's `apfsprogs` 0.2.0-1, which the devcontainer does not have:

```sh
truncate -s 1M container.img
mkapfs -L tsk -U 11111111-2222-3333-4444-555555555555 \
    -u 66666666-7777-8888-9999-aaaaaaaaaaaa container.img
xz -9 -T1 container.img
```

`-U` is the container's UUID and `-u` the volume's. `mkapfs` stamps the creation time, so a rebuild is not byte-identical; nothing checks that it is. `pstat` on it prints the container, one volume and `Formatted by: mkapfs by eafer`.
