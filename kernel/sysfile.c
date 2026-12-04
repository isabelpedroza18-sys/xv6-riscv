//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"


static struct sleeplock rename_lock;

void
renameinit(void)
{
  initsleeplock(&rename_lock, "rename");
}

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->append = (omode & O_APPEND) != 0;

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

// Returns 1 if anc is equal to desc or is an ancestor of desc, 0 otherwise.
// Caller must hold rename_lock and must NOT hold ilock on any inode.
static int
is_ancestor(struct inode *anc, struct inode *desc)
{
  struct inode *cur = idup(desc);
  while(1){
    if(cur == anc){
      iput(cur);
      return 1;
    }
    if(cur->inum == ROOTINO){
      iput(cur);
      return 0;
    }
    ilock(cur);
    struct inode *parent = dirlookup(cur, "..", 0);
    iunlock(cur);
    iput(cur);
    if(parent == 0)
      return 0;
    cur = parent;
  }
}
	
uint64
sys_rename(void)
{
 char oldpath[MAXPATH], newpath[MAXPATH]; // User-provided path strings
  char oname[DIRSIZ], nname[DIRSIZ];       // Final filename components (e.g., "old", "new")
  struct inode *odp = 0, *ndp = 0;         // Old parent directory, new parent directory
  struct inode *ip = 0, *tp = 0;           // Source inode (ip), existing target inode (tp)
  struct inode *first_dir = 0, *second_dir = 0; // Parent dirs ordered for deadlock-free locking
  struct dirent de;                        // Scratch buffer for reading/writing directory entries
  uint ooff, noff;                         // Byte offsets of old and new entries inside their parent dirs
  int r = -1;                              // Return value: stays -1 unless we reach the very end
  int ip_locked = 0, tp_locked = 0;        // Track which child locks we hold so cleanup unlocks safely

  // Copy oldpath and newpath strings from user space into kernel memory.
  if(argstr(0, oldpath, MAXPATH) < 0 || argstr(1, newpath, MAXPATH) < 0)
    return -1;

  // Serialize all renames globally: prevents two concurrent renames from
  // deadlocking against each other or forming a disconnected directory cycle.
  // Acquired BEFORE begin_op() so we never hold a transaction open while sleeping on rename_lock.
  acquiresleep(&rename_lock);

  // Start ONE file-system log transaction so all disk writes commit atomically.
  begin_op();

  // Resolve the parent directories and extract the last name component of each path.
  odp = nameiparent(oldpath, oname);
  ndp = nameiparent(newpath, nname);
  if(odp == 0 || ndp == 0)
    goto fail; // One of the parent directories doesn't exist

  // Reject attempts to rename "." or ".." since those are special directory links.
  if(namecmp(oname, ".") == 0 || namecmp(oname, "..") == 0 ||
     namecmp(nname, ".") == 0 || namecmp(nname, "..") == 0)
    goto fail;

  // --- PHASE 1: Pre-lock lookups & tree checks ---
  // We do these BEFORE locking both directories at once because is_ancestor()
  // walks up ".." pointers and cannot be called while holding directory locks.

  // Look up the source inode (ip) inside the old parent directory.
  ilock(odp);
  ip = dirlookup(odp, oname, 0);
  iunlock(odp);
  if(ip == 0)
    goto fail; // Source file/directory does not exist

  // Look up the target inode (tp) inside the new parent directory (may be 0 if new doesn't exist).
  ilock(ndp);
  tp = dirlookup(ndp, nname, 0);
  iunlock(ndp);

  // If old and new already refer to the exact same inode (same path or hard links),
  // POSIX says rename is a no-op and succeeds immediately.
  if(ip == tp){
    r = 0;
    goto fail;
  }

  // Cycle check: refuse to move a directory into its own subtree (e.g., rename("a", "a/b/c")).
  // If ip is an ancestor of ndp, moving ip under ndp would detach a loop from "/".
  if(is_ancestor(ip, ndp))
    goto fail;

  // Ancestor target check: refuse if the target tp is odp or an ancestor of odp
  // (e.g., rename("c/x/f", "c")). Otherwise we'd try to lock a child before its ancestor.
  if(tp != 0 && is_ancestor(tp, odp))
    goto fail;

  // Choose a deadlock-free lock order for the two parent directories:
  // 1. If one is an ancestor of the other, lock the ancestor FIRST (matches namex/create/unlink).
  // 2. If they are in unrelated branches, lock the one with the smaller inode number FIRST.
  if(odp == ndp){
    first_dir = odp;
    second_dir = 0; // Same directory: only lock it once
  } else if(is_ancestor(odp, ndp)){
    first_dir = odp;
    second_dir = ndp;
  } else if(is_ancestor(ndp, odp)){
    first_dir = ndp;
    second_dir = odp;
  } else if(odp->inum < ndp->inum){
    first_dir = odp;
    second_dir = ndp;
  } else {
    first_dir = ndp;
    second_dir = odp;
  }

  // Release our temporary pre-lock references to ip and tp before taking directory locks.
  // We will re-lookup them under the locks in case another process modified them.
  iput(ip); ip = 0;
  if(tp){ iput(tp); tp = 0; }

  // --- PHASE 2: Acquire locks & validate everything before writing ---

  // Lock parent directories in the safe order we just determined.
  ilock(first_dir);
  if(second_dir)
    ilock(second_dir);

  // Re-lookup source and target now that we hold the parent locks.
  // This also records their exact byte offsets (ooff and noff) in the directory files.
  if((ip = dirlookup(odp, oname, &ooff)) == 0)
    goto unlock_dirs; // Source was unlinked while we weren't holding the lock
  tp = dirlookup(ndp, nname, &noff);

  // Re-check same-inode case in case a concurrent link/unlink changed things.
  if(ip == tp){
    r = 0;
    goto unlock_dirs;
  }

  // Lock child inodes AFTER parent directories (parent -> child order).
  // If both ip and tp exist, lock the smaller inode number first to stay consistent.
  if(tp == 0){
    ilock(ip);
    ip_locked = 1;
  } else if(ip->inum < tp->inum){
    ilock(ip); ip_locked = 1;
    ilock(tp); tp_locked = 1;
  } else {
    ilock(tp); tp_locked = 1;
    ilock(ip); ip_locked = 1;
  }

  // Validate type compatibility and directory emptiness when replacing an existing target.
  if(tp != 0){
    if(ip->type == T_DIR && tp->type != T_DIR)
      goto unlock_dirs; // Directory cannot replace a regular file
    if(ip->type != T_DIR && tp->type == T_DIR)
      goto unlock_dirs; // Regular file cannot replace a directory
    if(tp->type == T_DIR && !isdirempty(tp))
      goto unlock_dirs; // Cannot overwrite a non-empty directory
  }

  // --- PHASE 3: Apply all disk modifications (every check has passed) ---

  // Step 3a: Create or overwrite the NEW directory entry first.
  // Doing this before removing the old entry ensures that if dirlink() fails
  // (e.g., disk full), nothing on disk has been modified yet.
  if(tp == 0){
    if(dirlink(ndp, nname, ip->inum) < 0)
      goto unlock_dirs; // Disk full or directory cannot grow
  } else {
    // Target already exists: overwrite its dirent in place with ip's inode number.
    // The name "new" never disappears, and we avoid an extra unlink+dirlink.
    memset(&de, 0, sizeof(de));
    de.inum = ip->inum;
    strncpy(de.name, nname, DIRSIZ);
    if(writei(ndp, 0, (uint64)&de, noff, sizeof(de)) != sizeof(de))
      panic("rename: overwrite dirent");

    // The replaced inode loses one directory link; write the updated nlink to disk.
    // If nlink hits 0 and no process has it open, iput(tp) below will free its blocks.
    tp->nlink--;
    iupdate(tp);
  }

  // Step 3b: Remove the OLD directory entry by zeroing out its dirent slot.
  // Note: ip->nlink does NOT change because one link was added and one was removed.
  memset(&de, 0, sizeof(de));
  if(writei(odp, 0, (uint64)&de, ooff, sizeof(de)) != sizeof(de))
    panic("rename: clear old dirent");

  // Step 3c: If we moved a directory, fix its ".." entry and parent link counts.
  // Remember: in xv6, a directory's nlink = 1 + (number of subdirectories inside it).
  if(ip->type == T_DIR){
    if(odp != ndp){
      // Moving directory to a DIFFERENT parent: update ip's ".." to point to ndp.
      uint dotdotoff;
      struct inode *dotdot = dirlookup(ip, "..", &dotdotoff);
      if(dotdot == 0)
        panic("rename: missing ..");
      iput(dotdot); // We only needed dotdotoff, not the old parent reference

      memset(&de, 0, sizeof(de));
      de.inum = ndp->inum;
      strncpy(de.name, "..", DIRSIZ);
      if(writei(ip, 0, (uint64)&de, dotdotoff, sizeof(de)) != sizeof(de))
        panic("rename: update ..");

      // Old parent lost a subdirectory (ip's ".." no longer points to odp).
      odp->nlink--;
      iupdate(odp);

      // New parent gains a subdirectory ONLY if we didn't replace an existing directory tp.
      // (If tp != 0, tp's ".." already counted toward ndp->nlink, so it's a 1-for-1 swap.)
      if(tp == 0){
        ndp->nlink++;
        iupdate(ndp);
      }
    } else if(tp != 0){
      // Moving directory within the SAME parent and replacing an empty directory tp:
      // The parent now has one fewer subdirectory overall, so decrement its nlink.
      odp->nlink--;
      iupdate(odp);
    }
  }

  // Everything succeeded!
  r = 0;

  // --- PHASE 4: Unlock, release references, and commit transaction ---
unlock_dirs:
  // Unlock in reverse order (children before parents).
  if(tp_locked)
    iunlock(tp);
  if(ip_locked)
    iunlock(ip);
  if(second_dir)
    iunlock(second_dir);
  if(first_dir)
    iunlock(first_dir);

fail:
  // Release all inode references INSIDE the transaction (before end_op).
  // If tp->nlink dropped to 0 and no process has it open, iput(tp) frees its disk blocks
  // as part of this same atomic transaction.
  if(tp)
    iput(tp);
  if(ip)
    iput(ip);
  if(odp)
    iput(odp);
  if(ndp)
    iput(ndp);

  // Commit all disk writes together to the log, then release the global rename lock.
  end_op();
  releasesleep(&rename_lock);
  return r;
}

