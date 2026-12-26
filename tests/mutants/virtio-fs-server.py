# tests/mutants/virtio-fs-server.py — 里程碑 virtio-fs-server 的源码变异体，由
# tests/mutate.py 读取
#
# 判据是 linux/fuse.h 和 Linux 的 FUSE 客户端（结构体长度、引用计数、谁发什么）、
# POSIX 的文件语义、OASIS VirtIO 的 File System Device。目录访问层的判据是两条自己定
# 的约束：碰不到共享目录之外的东西，不留下还不掉的 fd。

DIR = "src/fs/hostdir.c"
SRV = "src/fs/fuse_server.c"
DEV = "src/virtio/fs.c"
MQ = "src/virtio/msgq.c"
IOV = "src/iov.c"
GLUE = "src/virtio/fs_device.c"
TD = ["hostdir_test"]
TS = ["fuse_server_test"]
TV = ["virtio_fs_test"]
E2E = "virtio-fs-server"


def m(name, breaks, file, old, new, **how):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, **how)


MUTANTS = [
    # ---- 目录访问层：不离开共享目录 ----
    m("name-with-slash", "a name is one component", DIR, "strchr(name, '/') || ", "", tests=TD),
    m("name-dotdot", "nothing above the shared directory is reachable", DIR,
      ' || !strcmp(name, "..")', "", tests=TD),
    m("name-empty", "an empty name is the directory itself", DIR, "len == 0 || ", "", tests=TD),
    m("lookup-follows", "a symbolic link is resolved in the guest", DIR,
      "O_PATH | O_NOFOLLOW | O_CLOEXEC", "O_PATH | O_CLOEXEC", tests=TD),
    m("lookup-crosses-mounts", "inode numbers are only unique inside a file system", DIR,
      "RESOLVE_BENEATH | RESOLVE_NO_XDEV", "RESOLVE_BENEATH", tests=TD),
    m("create-follows", "O_EXCL keeps create from following a dangling link", DIR,
      "| O_CREAT | O_EXCL | O_CLOEXEC", "| O_CREAT | O_CLOEXEC", tests=TD),
    m("chown-follows", "chown of a link is about the link", DIR,
      'gid == keep ? keep : d->gid,\n                           AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW',
      'gid == keep ? keep : d->gid,\n                           AT_EMPTY_PATH * 0', tests=TD),
    m("device-nodes-made", "the guest cannot make device nodes on the host", DIR,
      "if (!S_ISREG(mode) && !S_ISFIFO(mode) && !S_ISSOCK(mode))", "if (S_ISDIR(mode))", tests=TD),
    m("fifo-opened", "opening a FIFO would block the I/O thread", DIR,
      "    else if (n->type == S_IFREG)\n", "    else if (n->type == S_IFREG || n->type == S_IFIFO)\n",
      tests=TD),
    m("open-flags-passed", "only access mode and the sync flags concern the host", DIR,
      "flags &= O_ACCMODE | O_TRUNC | O_SYNC | O_DSYNC;", "flags |= 0;", tests=TD),
    # ---- 目录访问层：节点和 fd ----
    m("node-per-lookup", "one inode is one node", DIR,
      "if (n->dev == st.st_dev && n->ino == st.st_ino) {", "if (!n->dev) {", tests=TD),
    m("known-node-leaks-fd", "the fd of a repeated lookup is closed", DIR,
      "            hostdir_close_fd(fd);\n            *out = hostdir_get(n);",
      "            *out = hostdir_get(n);", tests=TD),
    # 丢一半的桶：只丢一个的话，它可能恰好是空的，这取决于 inode 号
    m("grow-loses-nodes", "every node moves to the larger table", DIR,
      "    for (i = 0; i < nr; i++) {", "    for (i = nr / 2; i < nr; i++) {", tests=TD),
    m("no-fd-budget", "disks and the monitor need fds too", DIR,
      ">= atomic_load(&g_fd_limit)", ">= UINT32_MAX", tests=TD),
    m("umask-applied", "the guest has applied its own umask already", DIR,
      "    *saved = umask(0);", "    *saved = umask(022);", tests=TD),
    m("umask-not-restored", "the umask is back after a create", DIR,
      "    umask(saved);\n    return r;", "    return r;", tests=TD),
    m("umask-shared", "the umask belongs to the whole process", DIR,
      "result(unshare(CLONE_FS))", "0", tests=TD),
    m("owner-shown-raw", "host users mean nothing in the guest", DIR,
      "st->st_uid = st->st_uid == d->uid ? d->owner : HOSTDIR_NOBODY;", "", tests=TD),
    m("owner-ignored", "a file cannot belong to a guest user the host does not have", DIR,
      "if ((who.uid != 0 && who.uid != d->owner) || (who.gid != 0 && who.gid != d->owner))",
      "if (0)", tests=TD),
    m("owner-cannot-create", "the owner is who works in the directory", DIR,
      "(who.uid != 0 && who.uid != d->owner)", "(who.uid != 0)", tests=TD),
    m("owner-group-cannot-create", "the owner's group goes with it", DIR,
      "(who.gid != 0 && who.gid != d->owner)", "(who.gid != 0)", tests=TD),
    m("root-shut-out", "root in the guest can always create", DIR,
      "(who.uid != 0 && who.uid != d->owner)", "(who.uid != d->owner)", tests=TD),
    m("chown-to-root-faked", "chown must not succeed with another result", DIR,
      "(uid != d->owner && uid != keep)", "(uid && uid != d->owner && uid != keep)", tests=TD),
    m("group-shown-as-root", "uid and gid are mapped alike", DIR,
      "st->st_gid == d->gid ? d->owner", "st->st_gid == d->gid ? 0", tests=TD),
    m("owner-dropped", "owner= reaches the server", GLUE,
      "d->path, d->owner,", "d->path, 0,", suite=E2E,
      case="owner=1000 时 guest 的 1000 号用户能新建"),
    # ---- iovec ----
    m("iov-no-split", "a piece never crosses a segment", IOV,
      "left = left < len ? left : len;", "left = len;", tests=TS),
    m("iov-empty-segment", "segments may be empty", IOV,
      "*off >= iov[*i].iov_len)", "*off > iov[*i].iov_len)", tests=TS),
    # ---- FUSE：编号和引用 ----
    m("id-without-generation", "a number is dead once it was given back", SRV,
      "t->slot[i].gen == id >> 32 ?", "1 ?", tests=TS),
    m("lookup-not-counted", "every entry is one more reference", SRV,
      "        n->nlookup++;\n", "", tests=TS),
    m("forget-drops-at-once", "FORGET says how many references", SRV,
      "    n->nlookup -= nlookup;\n", "    n->nlookup = 0;\n", tests=TS),
    m("forget-more-than-held", "a wrong count must not free a node in use", SRV,
      "if (!n || nlookup > n->nlookup) {", "if (!n) {", tests=TS),
    m("forget-root", "the root outlives any FORGET", SRV,
      "    if (nodeid == FUSE_ROOT_ID)\n        return;\n", "", tests=TS),
    m("release-keeps-fd", "RELEASE closes the file", SRV,
      "    file_drop(s, a->fh);\n    return 0;", "    return 0;", tests=TS),
    m("init-keeps-old-client", "a new mount starts from nothing", SRV,
      "    drop_client_state(s);\n    s->ready = true;", "    s->ready = true;", tests=TS),
    m("requests-before-init", "a session begins with INIT", SRV,
      "if (!s->ready && r->hdr.opcode != FUSE_INIT)", "if (0)", tests=TS),
    # ---- FUSE：请求的形状 ----
    m("short-arguments", "arguments that are not there are not used", SRV,
      "r->in_len < op->arg_len || ", "", tests=TS),
    m("short-reply", "a change whose reply does not fit is not made", SRV,
      " || r->out_len < op->out_len)", ")", tests=TS),
    m("name-not-terminated", "a name ends inside the request", SRV,
      "        if (off > want) {", "        if (0) {", tests=TS),
    m("header-length-ignored", "the length in the header must be true", SRV,
      "if (r.hdr.len != in_len) {", "if (0) {", tests=TS),
    m("write-size-trusted", "WRITE carries the data it announces", SRV,
      " || a->size > r->in_len - WRITE_IN_LEN)", ")", tests=TS),
    m("open-out-by-sizeof", "the client's structures have the lengths of its version", SRV,
      "#define OPEN_OUT_LEN   16", "#define OPEN_OUT_LEN   24", tests=TS),
    m("forget-answered", "FORGET has no reply", SRV,
      "[FUSE_FORGET]      = { do_forget,      8,  0, .no_node = true, .no_reply = true }",
      "[FUSE_FORGET]      = { do_forget,      8,  0, .no_node = true }", tests=TS),
    # ---- FUSE：语义 ----
    m("mode-before-owner", "chown clears the setuid bit", SRV,
      "    if (ret == 0 && (a->valid & FATTR_MODE))\n"
      "        ret = hostdir_chmod(&s->dir, r->node, a->mode);\n"
      "    if (ret == 0 && (a->valid & FATTR_SIZE))",
      "    if (ret == 0 && (a->valid & FATTR_MODE) && !(a->valid & FATTR_UID))\n"
      "        ret = hostdir_chmod(&s->dir, r->node, a->mode);\n"
      "    if (ret == 0 && (a->valid & FATTR_SIZE))", tests=TS),
    m("size-by-name", "a file created read-only is writable through its fd", SRV,
      "    if (!(a->valid & FATTR_FH))\n", "    if (1)\n", tests=TS),
    m("append-at-offset", "the host decides where an append goes", SRV,
      "        flags = RWF_APPEND;", "        flags = 0;", tests=TS),
    m("append-write-back", "a page of the guest's cache has its own place", SRV,
      " && !(a->write_flags & FUSE_WRITE_CACHE)", "", tests=TS),
    m("rdev-by-glibc", "device numbers have the kernel's encoding", DIR,
      "(min & 0xff) | maj << 8 | (min & ~0xffu) << 12", "min | maj << 20", tests=TS),
    m("readdir-ignores-offset", "reading goes on where the client says", SRV,
      "lseek(f->fd, (off_t)a->offset, SEEK_SET)", "lseek(f->fd, 0, SEEK_CUR)", tests=TS),
    m("readdirplus-counts-lost-entry", "an entry that does not fit is not counted", SRV,
      "    if (total > r->out_len - at)\n        return 0;\n",
      "    if (total > r->out_len - at) {\n"
      "        if (plus && hostdir_lookup(&s->dir, r->node, de->d_name, &h) == 0)\n"
      "            fill_entry(s, h, &rec.e);\n"
      "        return 0;\n    }\n", tests=TS),
    m("copy-unbounded", "one copy must not hold up every other device", SRV,
      "a->len < COPY_MAX ? a->len : COPY_MAX", "a->len", tests=TS),
    # ---- 设备 ----
    m("used-len-is-buffer", "used len is what the device wrote", MQ,
      "vq_push(q, e, (uint32_t)written);",
      "vq_push(q, e, (uint32_t)vq_seg_len(in, e->n_in));", tests=TV),
    m("no-reply-room-ignored", "a chain without room for a reply breaks the queue", MQ,
      "    if (written < 0) {", "    if (written < -1) {", tests=TV),
    m("no-batch-limit", "vCPUs get the lock between batches", MQ,
      "left -= cost < left ? cost : left;", "(void)cost;", tests=TV),
    m("size-not-counted", "a large request is worth many small ones", MQ,
      "1 + (unsigned)(bytes / 65536)", "1", tests=TV),
    m("slow-not-counted", "a request that waited for the disk ends the batch", MQ,
      "slow ? VIRTIO_MSGQ_BATCH : ", "", tests=TV),
    m("reset-keeps-files", "a reset guest left its files open", DEV,
      "    .reset        = fs_reset,\n", "", tests=TV),
    m("queue-per-vcpu", "a request queue for each vCPU", DEV,
      "(nr_vcpus < max ? nr_vcpus : max)", "1", tests=TV),
    m("queues-not-capped", "no more queues than the transport can carry", DEV,
      "(nr_vcpus < max ? nr_vcpus : max)", "nr_vcpus", tests=TV),
    # ---- e2e ----
    m("e2e-one-queue", "requests of both CPUs have their own queue", GLUE,
      "(unsigned)ctx->vm->nr_vcpus);", "1);", suite=E2E,
      case="两侧的改动互相可见，重启后重新挂载"),
    m("e2e-unmount-keeps-nodes", "unmounting gives back every fd", SRV,
      "    drop_client_state(s);\n    vmm_info(\"%s: unmounted", "    vmm_info(\"%s: unmounted",
      suite=E2E,
      case="多个进程同时读写"),
    m("e2e-reset-keeps-files", "rebooting with open files gives back every fd", DEV,
      "    .reset        = fs_reset,\n", "", suite=E2E,
      case="多个进程同时读写"),
    m("e2e-both-back-ends", "one of the two back ends", GLUE,
      "if (!user == !dir) {", "if (!user && !dir) {", suite=E2E,
      case="shared-dir= 和 vhost-user= 同时给出时报错"),
]
