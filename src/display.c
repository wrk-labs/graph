/* See LICENSE file for copyright and license details. */
/* graph display — serve a local, read-only view of a repository
 *
 * Experimental. The repository stays the source of truth: this walks the tree
 * on every request. Between requests it keeps only what it can tell has not
 * changed — each note's links, and what each git work tree ignores. */

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "graph.h"
#include "ui.h"

#define MAX_BODY  (1 << 20)

#ifdef __APPLE__
#define MTIM(st) ((st).st_mtimespec)
#define CTIM(st) ((st).st_ctimespec)
#else
#define MTIM(st) ((st).st_mtim)
#define CTIM(st) ((st).st_ctim)
#endif

enum { T_DIR, T_NOTE, T_FILE, T_MISSING };

struct node {
	char path[512];		/* repository-relative; "" is the root */
	char name[256];
	int type;
	int lazy;		/* an ignored directory: shown, never entered */
	int noscan;		/* an ignored file: listed, never read for
				 * links or search */
	long size;		/* bytes; 0 for directories and missing */
	long mtime;		/* epoch seconds; 0 when unknown */
};

struct edge {
	int s, t;		/* t < 0 never happens: unresolved targets get
				 * a T_MISSING node so they are visible */
	char raw[256];
};

/* The arrays grow to whatever the repository holds — there is no node or
 * edge cap to hit. What bounds the tree in practice is .graphignore: the
 * scan does not enter ignored directories, so a dependency tree costs one
 * node however large it is. */
static struct node *nodes;
static struct edge *edges;
static int nnodes, nedges;
static int cap_nodes, cap_edges;
static int *hash;		/* path -> node index, -1 when empty */
static int hash_cap;		/* slots; kept at twice cap_nodes */
static char repo_root[PATH_MAX];
static char token[33];		/* per-run secret; requests must carry it */
static int srv_port;

/* Directory names and paths from .graphignore. */
#define MAX_IGNORE 128
static char ignore_pat[MAX_IGNORE][256];
static int nignore;

static const char *
type_name(int t)
{
	switch (t) {
	case T_DIR:     return "dir";
	case T_NOTE:    return "note";
	case T_MISSING: return "missing";
	default:        return "file";
	}
}

static void *
xrealloc(void *p, size_t n)
{
	if (!(p = realloc(p, n)))
		die("out of memory");
	return p;
}

/* The scan looks every path up once and the link pass once more per target,
 * which against a linear search turns the whole build quadratic — seconds per
 * request on a large tree. A hash over the paths keeps it flat. FNV-1a; the
 * table holds twice the node capacity, so it never fills past half and
 * probes stay short. */
static unsigned
hash_path(const char *s)
{
	unsigned h = 2166136261u;

	for (; *s; s++) {
		h ^= (unsigned char)*s;
		h *= 16777619u;
	}
	return h;
}

static int
find_node(const char *path)
{
	unsigned s;
	int i;

	if (!hash_cap)
		return -1;
	s = hash_path(path) % (unsigned)hash_cap;
	while ((i = hash[s]) >= 0) {
		if (!strcmp(nodes[i].path, path))
			return i;
		s = (s + 1) % (unsigned)hash_cap;
	}
	return -1;
}

static void
hash_insert(int i)
{
	unsigned s = hash_path(nodes[i].path) % (unsigned)hash_cap;

	while (hash[s] >= 0)
		s = (s + 1) % (unsigned)hash_cap;
	hash[s] = i;
}

static int
add_node(const char *path, const char *name, int type)
{
	int i;

	if ((i = find_node(path)) >= 0)
		return i;
	if (nnodes == cap_nodes) {
		cap_nodes = cap_nodes ? cap_nodes * 2 : 1024;
		nodes = xrealloc(nodes, (size_t)cap_nodes * sizeof(*nodes));
		hash_cap = cap_nodes * 2;
		hash = xrealloc(hash, (size_t)hash_cap * sizeof(*hash));
		memset(hash, -1, (size_t)hash_cap * sizeof(*hash));
		for (i = 0; i < nnodes; i++)
			hash_insert(i);
	}
	i = nnodes++;
	snprintf(nodes[i].path, sizeof(nodes[i].path), "%s", path);
	snprintf(nodes[i].name, sizeof(nodes[i].name), "%s", name);
	nodes[i].type = type;
	nodes[i].lazy = 0;
	nodes[i].noscan = 0;
	nodes[i].size = 0;
	nodes[i].mtime = 0;
	hash_insert(i);
	return i;
}

static int
has_suffix(const char *s, const char *suf)
{
	size_t ls = strlen(s), lf = strlen(suf);

	return ls >= lf && !strcmp(s + ls - lf, suf);
}

/* ---- ignores ----
 *
 * .graphignore at the repository root names what is shown but not read. A
 * matched directory is added and never entered — a dependency tree costs
 * one node however large it is, its contents reachable through the lazy
 * rules further down, listed level by level as the UI opens it. A matched
 * file stays in the tree, readable and editable, but is never opened for
 * [[links]] and never answers a search.
 *
 * One pattern per line; blank lines and # comments are skipped. A bare name
 * matches that name anywhere in the tree; a pattern with a slash matches
 * one repository-relative path, a leading slash anchoring a root-level name
 * (/README.md) that a bare name could only mean everywhere; a leading *
 * matches by name suffix, which is the form a file usually wants
 * (*.gen.md). */

static void
load_ignores(void)
{
	char abs[PATH_MAX], line[512];
	FILE *f;
	size_t n;
	char *p;

	nignore = 0;
	if (join_path(abs, sizeof(abs), repo_root, ".graphignore") < 0)
		return;
	if (!(f = fopen(abs, "r")))
		return;
	while (nignore < MAX_IGNORE && fgets(line, sizeof(line), f)) {
		p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		n = strcspn(p, "\r\n");
		p[n] = '\0';
		while (n && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '/'))
			p[--n] = '\0';
		if (!n || *p == '#' || n >= sizeof(ignore_pat[0]))
			continue;
		memcpy(ignore_pat[nignore++], p, n + 1);
	}
	fclose(f);
}

static int
ignored_name(const char *rel, const char *name)
{
	const char *p;
	int i;

	for (i = 0; i < nignore; i++) {
		p = ignore_pat[i];
		if (p[0] == '/' ? !strcmp(rel, p + 1) :
		    strchr(p, '/') ? !strcmp(rel, p) :
		    p[0] == '*' ? has_suffix(name, p + 1) :
		    !strcmp(name, p))
			return 1;
	}
	return 0;
}

/* ---- path maps ----
 *
 * The caches below are looked up by repository-relative path. An open
 * addressed table of borrowed keys, probed like the node table and never
 * more than half full. */

struct smap {
	const char **key;
	int *val;
	int n, cap;
};

static int
smap_get(const struct smap *m, const char *k)
{
	unsigned s;

	if (!m->cap)
		return -1;
	for (s = hash_path(k) % (unsigned)m->cap; m->key[s];
	    s = (s + 1) % (unsigned)m->cap)
		if (!strcmp(m->key[s], k))
			return m->val[s];
	return -1;
}

/* A key already there keeps its value. */
static void
smap_put(struct smap *m, const char *k, int v)
{
	const char **okey = m->key;
	int *oval = m->val, ocap = m->cap, i;
	unsigned s;

	if (2 * (m->n + 1) > m->cap) {
		m->cap = m->cap ? m->cap * 2 : 1024;
		m->key = xrealloc(NULL, (size_t)m->cap * sizeof(*m->key));
		m->val = xrealloc(NULL, (size_t)m->cap * sizeof(*m->val));
		memset(m->key, 0, (size_t)m->cap * sizeof(*m->key));
		m->n = 0;
		for (i = 0; i < ocap; i++)
			if (okey[i])
				smap_put(m, okey[i], oval[i]);
		free(okey);
		free(oval);
	}
	for (s = hash_path(k) % (unsigned)m->cap; m->key[s];
	    s = (s + 1) % (unsigned)m->cap)
		if (!strcmp(m->key[s], k))
			return;
	m->key[s] = k;
	m->val[s] = v;
	m->n++;
}

static void
smap_clear(struct smap *m)
{
	if (m->cap)
		memset(m->key, 0, (size_t)m->cap * sizeof(*m->key));
	m->n = 0;
}

static unsigned build_gen;	/* bumped by every build; marks cache use */

static long long
nsec(struct timespec t)
{
	return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* ---- git ignores ----
 *
 * A git work tree in the repository already says what in it is generated
 * rather than written — caches, builds, environments, dependencies — and the
 * scan takes its word: a path git ignores is treated as .graphignore treats
 * its own, shown but never entered or read. Untracked paths only; a tracked
 * file is wanted whatever the patterns say.
 *
 * Asking git costs a process per work tree, too much for every request, so
 * the answer is kept. Each pass over a work tree sums a fingerprint of the
 * directories it enters and their .gitignore files; a directory's mtime
 * moves whenever an entry is added, removed or renamed in it. When the sum
 * differs from the one kept, git is asked again and the work tree walked
 * again on the new answer, so no request is served on a stale one. A
 * changed global excludes file is not watched; it is seen at the next
 * change to the tree. Without git, or where git declines a work tree,
 * nothing is ignored on its behalf. */

struct worktree {
	char path[512];		/* repository-relative; "" is the root */
	char *buf;		/* ignored paths, repository-relative, each
				 * ending in NUL */
	size_t len;
	unsigned long long sig;	/* fingerprint the answer belongs to */
	unsigned long long cur;	/* fingerprint of the pass under way */
	unsigned gen;
};

static struct worktree *trees;
static int ntrees;
static struct smap gitignored;	/* ignored paths of the trees entered */

/* Run git in the work tree at abs and return what it printed, or NULL when
 * it could not run or failed. The environment that could point it at
 * another repository is cleared, and fsmonitor is off: a hook named in a
 * work tree's config must not run because the tree was looked at. */
static char *
git_ignored(const char *abs, size_t *len)
{
	char *buf = NULL;
	size_t cap = 0, n = 0;
	ssize_t r;
	pid_t pid;
	int p[2], st, nul;

	if (pipe(p) < 0)
		return NULL;
	if ((pid = fork()) < 0) {
		close(p[0]);
		close(p[1]);
		return NULL;
	}
	if (pid == 0) {
		if ((nul = open("/dev/null", O_RDWR)) >= 0) {
			dup2(nul, 0);
			dup2(nul, 2);
		}
		dup2(p[1], 1);
		close(p[0]);
		close(p[1]);
		unsetenv("GIT_DIR");
		unsetenv("GIT_WORK_TREE");
		unsetenv("GIT_INDEX_FILE");
		unsetenv("GIT_COMMON_DIR");
		setenv("GIT_OPTIONAL_LOCKS", "0", 1);
		execlp("git", "git", "-c", "core.fsmonitor=false", "-C", abs,
		    "ls-files", "-z", "--others", "--ignored",
		    "--exclude-standard", "--directory", (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	for (;;) {
		if (n == cap) {
			cap = cap ? cap * 2 : 4096;
			buf = xrealloc(buf, cap);
		}
		if ((r = read(p[0], buf + n, cap - n)) < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		n += (size_t)r;
	}
	close(p[0]);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		free(buf);
		return NULL;
	}
	*len = n;
	return buf;
}

/* Ask git again for tree t, keeping its answer as repository paths. */
static void
tree_fetch(int t, const char *abs)
{
	char *out, *p, *e;
	size_t len, n, pl = strlen(trees[t].path);
	FILE *m;

	free(trees[t].buf);
	trees[t].buf = NULL;
	trees[t].len = 0;
	if (!(out = git_ignored(abs, &len)))
		return;
	if (!(m = open_memstream(&trees[t].buf, &trees[t].len))) {
		free(out);
		return;
	}
	for (p = out; p < out + len; p = e + 1) {
		if (!(e = memchr(p, '\0', (size_t)(out + len - p))))
			break;
		n = (size_t)(e - p);
		while (n && p[n - 1] == '/')	/* a directory */
			n--;
		if (!n)
			continue;
		if (pl) {
			fputs(trees[t].path, m);
			fputc('/', m);
		}
		fwrite(p, 1, n, m);
		fputc('\0', m);
	}
	fclose(m);
	free(out);
}

static void
tree_mark(int t)
{
	char *p;

	if (!trees[t].buf)
		return;
	for (p = trees[t].buf; p < trees[t].buf + trees[t].len; p += strlen(p) + 1)
		smap_put(&gitignored, p, 1);
}

/* Fold one file's identity into tree t's fingerprint. Addition, so the
 * order readdir hands entries over in does not matter. */
static void
tree_sum(int t, const char *rel, unsigned salt, const struct stat *st)
{
	unsigned long long h = hash_path(rel) ^ ((unsigned long long)salt << 32);

	h ^= (unsigned long long)nsec(MTIM(*st));
	h *= 0x9e3779b97f4a7c15ULL;
	h ^= (unsigned long long)st->st_size + (h >> 29);
	h *= 0xbf58476d1ce4e5b9ULL;
	trees[t].cur += h ^ (h >> 32);
}

/* The work tree rooted at abs, from the cache or asked for now. *fresh says
 * git was asked in this call. */
static int
tree_enter(const char *abs, const char *rel, int *fresh)
{
	int t;

	for (t = 0; t < ntrees; t++)
		if (!strcmp(trees[t].path, rel))
			break;
	*fresh = t == ntrees;
	if (*fresh) {
		trees = xrealloc(trees, (size_t)(ntrees + 1) * sizeof(*trees));
		memset(&trees[t], 0, sizeof(trees[t]));
		snprintf(trees[t].path, sizeof(trees[t].path), "%s", rel);
		ntrees++;
		tree_fetch(t, abs);
	}
	trees[t].gen = build_gen;
	tree_mark(t);
	return t;
}

/* Start a pass over tree t: what lives in .git and decides ignores is part
 * of the fingerprint too. */
static void
tree_begin(int t, const char *abs)
{
	char path[PATH_MAX];
	struct stat st;

	trees[t].cur = 0;
	if (join_path(path, sizeof(path), abs, ".git/info/exclude") == 0 &&
	    stat(path, &st) == 0)
		tree_sum(t, trees[t].path, 1, &st);
}

/* Forget work trees the last build did not enter. */
static void
trees_sweep(void)
{
	int i, j;

	for (i = j = 0; i < ntrees; i++) {
		if (trees[i].gen == build_gen)
			trees[j++] = trees[i];
		else
			free(trees[i].buf);
	}
	ntrees = j;
}

static int
ignored(const char *rel, const char *name)
{
	return ignored_name(rel, name) || smap_get(&gitignored, rel) >= 0;
}

/* Undo the nodes added since mark, so a subtree can be walked again. */
static void
drop_nodes(int mark)
{
	int i;

	nnodes = mark;
	memset(hash, -1, (size_t)hash_cap * sizeof(*hash));
	for (i = 0; i < nnodes; i++)
		hash_insert(i);
}

static void walk(const char *abs, const char *rel, int t);

/* Enter a directory. One holding .git starts a work tree of its own: its
 * first pass runs on the ignores kept, and if the pass finds the tree has
 * moved since they were fetched, they are fetched again and the tree walked
 * again. t is the work tree the directory belongs to, -1 for none. */
static void
scan(const char *abs, const char *rel, int t)
{
	char git[PATH_MAX];
	struct stat st;
	int mark, fresh, i;

	if (join_path(git, sizeof(git), abs, ".git") < 0 || lstat(git, &st) < 0) {
		walk(abs, rel, t);
		return;
	}
	t = tree_enter(abs, rel, &fresh);
	mark = nnodes;
	tree_begin(t, abs);
	walk(abs, rel, t);
	if (!fresh && trees[t].cur != trees[t].sig) {
		tree_fetch(t, abs);
		smap_clear(&gitignored);
		for (i = 0; i < ntrees; i++)
			if (trees[i].gen == build_gen)
				tree_mark(i);
		drop_nodes(mark);
		tree_begin(t, abs);
		walk(abs, rel, t);
	}
	trees[t].sig = trees[t].cur;
}

/* List a directory, adding a node per directory and file. Dotfiles are
 * skipped: .graph is Graph's own business, and the rest is editor and OS
 * litter. An ignored directory is added and left shut. */
static void
walk(const char *abs, const char *rel, int t)
{
	DIR *d;
	struct dirent *e;
	struct stat st;
	char child_abs[PATH_MAX], child_rel[512];
	int n;

	if (t >= 0) {
		if (stat(abs, &st) == 0)
			tree_sum(t, rel, 2, &st);
		if (join_path(child_abs, sizeof(child_abs), abs, ".gitignore") == 0 &&
		    lstat(child_abs, &st) == 0)
			tree_sum(t, rel, 3, &st);
	}
	if (!(d = opendir(abs)))
		return;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		if (join_path(child_abs, sizeof(child_abs), abs, e->d_name) < 0)
			continue;
		/* a name that does not fit would be truncated into a name for
		 * something else, so it is left out entirely */
		if (*rel)
			n = snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, e->d_name);
		else
			n = snprintf(child_rel, sizeof(child_rel), "%s", e->d_name);
		if (n < 0 || (size_t)n >= sizeof(child_rel))
			continue;
		if (lstat(child_abs, &st) < 0)
			continue;
		if (S_ISLNK(st.st_mode)) {
			/* a link that leaves the tree would make whatever it
			 * points at readable and writable through the page */
			char real[PATH_MAX];
			size_t rl = strlen(repo_root);

			if (!realpath(child_abs, real) ||
			    strncmp(real, repo_root, rl) ||
			    (real[rl] && real[rl] != '/'))
				continue;
			if (stat(child_abs, &st) < 0)
				continue;
		}
		if (S_ISDIR(st.st_mode)) {
			int ni = add_node(child_rel, e->d_name, T_DIR);

			if (ignored(child_rel, e->d_name))
				nodes[ni].lazy = 1;
			else
				scan(child_abs, child_rel, t);
		} else if (S_ISREG(st.st_mode)) {
			int ni = add_node(child_rel, e->d_name,
			    has_suffix(e->d_name, ".md") ? T_NOTE : T_FILE);
			nodes[ni].noscan = ignored(child_rel, e->d_name);
			nodes[ni].size = (long)st.st_size;
			nodes[ni].mtime = (long)st.st_mtime;
		}
	}
	closedir(d);
}

/* Resolution order, matching the plan: exact path, then `.md` appended, then
 * directory. No global name lookup, so no index is needed. */
static int
resolve(const char *target, const char *from_dir)
{
	/* Wide enough for the longest join a caller can hand over — a full
	 * node path, a separator and a full link target — so the candidate is
	 * always formed whole. Anything that long matches no node anyway; the
	 * point is that it fails by lookup rather than by truncation. */
	char buf[sizeof(nodes[0].path) + sizeof(edges[0].raw) + 1];
	int i;

	if (!strncmp(target, "./", 2)) {
		if (*from_dir)
			snprintf(buf, sizeof(buf), "%s/%s", from_dir, target + 2);
		else
			snprintf(buf, sizeof(buf), "%s", target + 2);
	} else {
		snprintf(buf, sizeof(buf), "%s", target);
	}
	if ((i = find_node(buf)) >= 0)
		return i;

	{
		char md[sizeof(buf) + 3];

		snprintf(md, sizeof(md), "%s.md", buf);
		if ((i = find_node(md)) >= 0)
			return i;
	}
	return -1;
}

static char *
slurp(const char *abs, size_t *len)
{
	FILE *f;
	char *buf;
	long n;

	if (!(f = fopen(abs, "rb")))
		return NULL;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	rewind(f);
	if (n < 0 || n > MAX_BODY) {
		fclose(f);
		return NULL;
	}
	if (!(buf = malloc((size_t)n + 1))) {
		fclose(f);
		return NULL;
	}
	*len = fread(buf, 1, (size_t)n, f);
	buf[*len] = '\0';
	fclose(f);
	return buf;
}

/* ---- links ----
 *
 * Reading every note on every request is what made a large repository slow,
 * and between two requests almost none of them change. What a note links to
 * is kept with the identity of the file it was read from — device, inode,
 * size, modification and change times to the nanosecond — and the note is
 * read again when any of those moves; the change time catches a write that
 * put the old mtime back. Only the targets are kept: they are resolved
 * against the tree of each build, as before. */

struct links {
	char path[512];
	dev_t dev;
	ino_t ino;
	off_t size;
	long long mt, ct;
	char *raw;		/* targets, each ending in NUL */
	size_t len;
	unsigned gen;
};

static struct links **lcache;
static int nlcache;
static struct smap lmap;	/* path -> index in lcache */

static int
links_current(const struct links *c, const struct stat *st)
{
	return c->dev == st->st_dev && c->ino == st->st_ino &&
	    c->size == st->st_size && c->mt == nsec(MTIM(*st)) &&
	    c->ct == nsec(CTIM(*st));
}

/* Pull [[targets]] out of a note's text, each written to out ending in NUL.
 * An alias after `|` is display sugar; the part before it is the path. */
static void
parse_links(char *src, FILE *out)
{
	char target[256];
	char *p, *q, *bar;
	size_t n;
	int fenced = 0, ticks = 0;

	/* Walk the text tracking code context, so a `[[link]]` shown as an
	 * example — as the notes about this very syntax do — is not mistaken
	 * for a reference. */
	for (p = src; *p; p++) {
		if (p == src || p[-1] == '\n') {
			if (!strncmp(p, "```", 3)) {
				fenced = !fenced;
				p += 2;
				continue;
			}
			ticks = 0;
		}
		if (*p == '`')
			ticks++;
		if (fenced || (ticks & 1))
			continue;
		if (p[0] != '[' || p[1] != '[')
			continue;
		if (!(q = strstr(p + 2, "]]")))
			break;
		n = (size_t)(q - (p + 2));
		if (n == 0 || n >= sizeof(target))
			continue;
		memcpy(target, p + 2, n);
		target[n] = '\0';
		if ((bar = strchr(target, '|')))
			*bar = '\0';
		while (n && (target[n - 1] == ' ' || target[n - 1] == '\t'))
			target[--n] = '\0';
		if (!*target)
			continue;

		fwrite(target, 1, strlen(target) + 1, out);
		p = q + 1;
	}
}

/* Read a note's targets into the cache: slot i when it held an older
 * reading, a new entry when i < 0. NULL when the note cannot be read. */
static struct links *
read_links(const char *abs, const char *rel, const struct stat *st, int i)
{
	struct links *c;
	char *src, *raw;
	size_t len, rlen;
	FILE *m;

	if (!(src = slurp(abs, &len)))
		return NULL;
	if (!(m = open_memstream(&raw, &rlen))) {
		free(src);
		return NULL;
	}
	parse_links(src, m);
	fclose(m);
	free(src);

	if (i >= 0) {
		c = lcache[i];
		free(c->raw);
	} else {
		c = xrealloc(NULL, sizeof(*c));
		snprintf(c->path, sizeof(c->path), "%s", rel);
		lcache = xrealloc(lcache, (size_t)(nlcache + 1) * sizeof(*lcache));
		lcache[nlcache] = c;
		smap_put(&lmap, c->path, nlcache++);
	}
	c->dev = st->st_dev;
	c->ino = st->st_ino;
	c->size = st->st_size;
	c->mt = nsec(MTIM(*st));
	c->ct = nsec(CTIM(*st));
	c->raw = raw;
	c->len = rlen;
	return c;
}

static void
extract_links(int from)
{
	char abs[PATH_MAX], dir[512];
	struct stat st;
	struct links *c;
	const char *target;
	char *p;
	int i, to;

	if (join_path(abs, sizeof(abs), repo_root, nodes[from].path) < 0)
		return;
	if (stat(abs, &st) < 0)
		return;
	if ((i = smap_get(&lmap, nodes[from].path)) >= 0 &&
	    links_current(lcache[i], &st))
		c = lcache[i];
	else if (!(c = read_links(abs, nodes[from].path, &st, i)))
		return;
	c->gen = build_gen;

	snprintf(dir, sizeof(dir), "%s", nodes[from].path);
	if ((p = strrchr(dir, '/')))
		*p = '\0';
	else
		dir[0] = '\0';

	for (target = c->raw; target < c->raw + c->len;
	    target += strlen(target) + 1) {
		to = resolve(target, dir);
		if (to < 0) {
			/* Surface the gap rather than dropping the link. An
			 * unresolved link is not an error, but it is worth
			 * seeing. */
			to = add_node(target, target, T_MISSING);
		}
		if (nedges == cap_edges) {
			cap_edges = cap_edges ? cap_edges * 2 : 1024;
			edges = xrealloc(edges, (size_t)cap_edges * sizeof(*edges));
		}
		edges[nedges].s = from;
		edges[nedges].t = to;
		snprintf(edges[nedges].raw, sizeof(edges[nedges].raw), "%s", target);
		nedges++;
	}
}

/* Forget the links of notes the last build did not read. */
static void
links_sweep(void)
{
	int i, j;

	for (i = j = 0; i < nlcache; i++) {
		if (lcache[i]->gen == build_gen) {
			lcache[j++] = lcache[i];
		} else {
			free(lcache[i]->raw);
			free(lcache[i]);
		}
	}
	if (j == nlcache)
		return;
	nlcache = j;
	smap_clear(&lmap);
	for (i = 0; i < nlcache; i++)
		smap_put(&lmap, lcache[i]->path, i);
}

static void
build(void)
{
	int i, n;

	build_gen++;
	nnodes = nedges = 0;
	if (hash)
		memset(hash, -1, (size_t)hash_cap * sizeof(*hash));
	smap_clear(&gitignored);
	load_ignores();
	add_node("", "", T_DIR);
	scan(repo_root, "", -1);
	trees_sweep();
	n = nnodes;			/* missing nodes get appended below */
	for (i = 0; i < n; i++)
		if (nodes[i].type == T_NOTE && !nodes[i].noscan)
			extract_links(i);
	links_sweep();
}

/* ---- http ---- */

static void
json_str(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			fprintf(f, "\\%c", *s);
		else if ((unsigned char)*s < 0x20)
			fprintf(f, "\\u%04x", *s);
		else
			fputc(*s, f);
	}
	fputc('"', f);
}

/* extra: further header lines, each ending in \r\n, or "". */
static void
send_head_x(FILE *f, const char *status, const char *type, size_t len,
    const char *extra)
{
	fprintf(f,
	    "HTTP/1.1 %s\r\n"
	    "Content-Type: %s\r\n"
	    "Content-Length: %zu\r\n"
	    "Cache-Control: no-store\r\n"
	    "X-Content-Type-Options: nosniff\r\n"
	    "%s"
	    "Connection: close\r\n\r\n",
	    status, type, len, extra);
}

static void
send_head(FILE *f, const char *status, const char *type, size_t len)
{
	send_head_x(f, status, type, len, "");
}

/* The page itself. Scripts and styles are inline, so those stay open; the
 * rest is pinned to this origin, nothing may frame it, and no referrer
 * leaks a repository path to a site a note links to. */
#define PAGE_HEADERS \
	"Content-Security-Policy: default-src 'self'; " \
	    "script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; " \
	    "img-src 'self' data: http: https:; frame-src 'self'; " \
	    "connect-src 'self'; object-src 'none'; base-uri 'none'; " \
	    "form-action 'none'; frame-ancestors 'none'\r\n" \
	"Referrer-Policy: no-referrer\r\n" \
	"X-Frame-Options: DENY\r\n"

static void
send_text(FILE *f, const char *status, const char *type, const char *body, size_t len)
{
	send_head(f, status, type, len);
	fwrite(body, 1, len, f);
}

/* What /api/open will hand to the desktop, by extension. The list rides in
 * /api/graph too, so the page can withhold the open affordance from a file a
 * request would only be refused for. (The executable-bit refusal stays
 * server-side; a mode bit is not in the tree the page sees.) */
static const char *const viewer_exts[] = {
	/* images */
	".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".tif",
	".tiff", ".heic", ".heif", ".avif", ".ico",
	/* documents */
	".pdf", ".txt", ".text", ".md", ".markdown", ".rtf", ".csv",
	".tsv", ".log", ".json", ".xml", ".yaml", ".yml",
	/* office / iWork */
	".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx", ".odt",
	".ods", ".odp", ".pages", ".numbers", ".key",
	/* audio */
	".mp3", ".wav", ".flac", ".aac", ".m4a", ".ogg", ".oga",
	".opus", ".aiff",
	/* video */
	".mp4", ".mov", ".m4v", ".webm", ".mkv", ".avi", ".mpg",
	".mpeg",
	/* ebook */
	".epub", NULL
};

static void
send_graph(FILE *f)
{
	char *buf;
	size_t len;
	FILE *m;
	int i;

	if (!(m = open_memstream(&buf, &len)))
		return;
	fputs("{\"root\":", m);
	json_str(m, repo_root);
	fputs(",\"viewer\":[", m);
	for (i = 0; viewer_exts[i]; i++) {
		if (i)
			fputc(',', m);
		json_str(m, viewer_exts[i]);
	}
	fputs("],\"nodes\":[", m);
	for (i = 0; i < nnodes; i++) {
		if (i)
			fputc(',', m);
		fputs("{\"path\":", m);
		json_str(m, nodes[i].path);
		fputs(",\"name\":", m);
		json_str(m, nodes[i].name);
		fprintf(m, ",\"type\":\"%s\",\"size\":%ld,\"mtime\":%ld%s}",
		    type_name(nodes[i].type), nodes[i].size, nodes[i].mtime,
		    nodes[i].lazy ? ",\"lazy\":true" : "");
	}
	fputs("],\"edges\":[", m);
	for (i = 0; i < nedges; i++) {
		if (i)
			fputc(',', m);
		fprintf(m, "{\"s\":%d,\"t\":%d,\"raw\":", edges[i].s,
		    nodes[edges[i].t].type == T_MISSING ? -1 : edges[i].t);
		json_str(m, edges[i].raw);
		fputc('}', m);
	}
	fputs("]}", m);
	fclose(m);

	send_text(f, "200 OK", "application/json", buf, len);
	free(buf);
}

/* Case-insensitive substring search across note contents. Grep, essentially:
 * no index, no ranking, no stemming — the tree is small and the filesystem is
 * fast enough that pretending otherwise would only add ways to be wrong. */
static void
send_search(FILE *f, const char *q)
{
	char abs[PATH_MAX], *buf, *m;
	char *line, *next, lower[1024], needle[256];
	size_t len, i, n;
	char *json;
	size_t jlen;
	FILE *o;
	int node, lineno, hits = 0;

	for (i = 0; q[i] && i < sizeof(needle) - 1; i++)
		needle[i] = (char)tolower((unsigned char)q[i]);
	needle[i] = '\0';

	if (!(o = open_memstream(&json, &jlen)))
		return;
	fputs("{\"hits\":[", o);

	for (node = 0; node < nnodes && hits < 200; node++) {
		if (nodes[node].type != T_NOTE || nodes[node].noscan)
			continue;
		if (join_path(abs, sizeof(abs), repo_root, nodes[node].path) < 0)
			continue;
		if (!(buf = slurp(abs, &len)))
			continue;
		lineno = 0;
		for (line = buf; line && *line; line = next) {
			if ((next = strchr(line, '\n')))
				*next++ = '\0';
			lineno++;
			n = strlen(line);
			if (n >= sizeof(lower))
				n = sizeof(lower) - 1;
			for (i = 0; i < n; i++)
				lower[i] = (char)tolower((unsigned char)line[i]);
			lower[n] = '\0';
			if (!(m = strstr(lower, needle)))
				continue;
			if (hits++)
				fputc(',', o);
			fputs("{\"path\":", o);
			json_str(o, nodes[node].path);
			fprintf(o, ",\"line\":%d,\"text\":", lineno);
			json_str(o, line);
			fputc('}', o);
			if (hits >= 200)
				break;
		}
		free(buf);
	}
	fprintf(o, "],\"n\":%d}", hits);
	fclose(o);
	send_text(f, "200 OK", "application/json", json, jlen);
	free(json);
}

static int
hexval(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* In place; the result is never longer than the input. Only two real hex
 * digits make an escape — sscanf's %x would also take a sign or a space. */
static void
url_decode(char *s)
{
	char *o = s;
	int hi, lo;

	for (; *s; s++) {
		if (*s == '%' && (hi = hexval(s[1])) >= 0 && (lo = hexval(s[2])) >= 0) {
			*o++ = (char)(hi << 4 | lo);
			s += 2;
		} else if (*s == '+') {
			*o++ = ' ';
		} else {
			*o++ = *s;
		}
	}
	*o = '\0';
}

/* ---- lazy paths ----
 *
 * The scan is the gate for reads and writes: a path it found is served, and
 * anything else is turned away, which rules out traversal without any string
 * surgery. Ignored directories put a second door in that wall — their
 * contents are real and shown, but never scanned. A lazy path is admitted
 * when it is spelled plainly — no empty, dot or dot-dot parts, the same
 * censure the scan applies — and its nearest scanned ancestor is an ignored
 * directory, so the only unscanned ground it crosses is ground the scan
 * chose not to enter. */
static int
lazy_ok(const char *rel)
{
	char buf[512];
	const char *p, *q;
	char *slash;
	int i;

	if (strlen(rel) >= sizeof(buf))
		return 0;
	for (p = rel; *p; p = *q ? q + 1 : q) {
		if (!(q = strchr(p, '/')))
			q = p + strlen(p);
		if (q == p || p[0] == '.')
			return 0;
	}
	snprintf(buf, sizeof(buf), "%s", rel);
	while ((slash = strrchr(buf, '/'))) {
		*slash = '\0';
		if ((i = find_node(buf)) >= 0)
			return nodes[i].type == T_DIR && nodes[i].lazy;
	}
	return 0;
}

/* Resolve a lazy path to its absolute name, refusing one that leaves the
 * repository through a symlink. The scan vets its own entries link by link;
 * this is the same rule for the road it never walked. */
static int
lazy_abs(const char *rel, char *abs, size_t n)
{
	char real[PATH_MAX];
	size_t rl = strlen(repo_root);

	if (join_path(abs, n, repo_root, rel) < 0)
		return -1;
	if (!realpath(abs, real) || strncmp(real, repo_root, rl) ||
	    (real[rl] && real[rl] != '/'))
		return -1;
	return 0;
}

/* Where every file read and write starts: the path is admitted when the scan
 * found it as a file, or when the lazy rules accept it and it names a regular
 * file. Fills abs and returns 0; directories and everything else are -1. */
static int
readable_abs(const char *rel, char *abs, size_t n)
{
	struct stat st;
	int i;

	if ((i = find_node(rel)) >= 0) {
		if (nodes[i].type == T_DIR || nodes[i].type == T_MISSING)
			return -1;
		return join_path(abs, n, repo_root, rel);
	}
	if (!lazy_ok(rel) || lazy_abs(rel, abs, n) < 0)
		return -1;
	if (stat(abs, &st) < 0 || !S_ISREG(st.st_mode))
		return -1;
	return 0;
}

/* Failures are named for what they are: a path the scan does not know is
 * not found, a file past the text cap is too large, and one that cannot be
 * read says so — "not found" for a file whose size the page just printed
 * would be a lie. */
static void
send_file(FILE *f, const char *rel)
{
	char abs[PATH_MAX];
	struct stat st;
	char *body;
	size_t len;
	const char *msg;

	if (readable_abs(rel, abs, sizeof(abs)) < 0) {
		send_text(f, "404 Not Found", "text/plain", "not found", 9);
		return;
	}
	if (stat(abs, &st) == 0 && st.st_size > MAX_BODY) {
		msg = "too large to show as text; open it instead";
		send_text(f, "413 Payload Too Large", "text/plain", msg, strlen(msg));
		return;
	}
	if (!(body = slurp(abs, &len))) {
		msg = "cannot read this file";
		send_text(f, "500 Internal Server Error", "text/plain", msg, strlen(msg));
		return;
	}
	send_text(f, "200 OK", "text/plain; charset=utf-8", body, len);
	free(body);
}

/* One level of an ignored directory, listed on demand. The same shape the
 * scan produces, without joining the index: the UI grafts the entries onto
 * the tree it already shows, and asks again a level further down. */
static void
send_ls(FILE *f, const char *rel)
{
	char abs[PATH_MAX], child[PATH_MAX];
	DIR *d;
	struct dirent *e;
	struct stat st;
	FILE *o;
	char *json;
	size_t jlen;
	int i, ok, first = 1;

	if ((i = find_node(rel)) >= 0)
		ok = nodes[i].type == T_DIR && nodes[i].lazy;
	else
		ok = lazy_ok(rel);
	if (!ok || lazy_abs(rel, abs, sizeof(abs)) < 0 || !(d = opendir(abs))) {
		send_text(f, "404 Not Found", "text/plain", "not found", 9);
		return;
	}
	if (!(o = open_memstream(&json, &jlen))) {
		closedir(d);
		return;
	}
	fputs("{\"entries\":[", o);
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		if (join_path(child, sizeof(child), abs, e->d_name) < 0)
			continue;
		if (lstat(child, &st) < 0)
			continue;
		if (S_ISLNK(st.st_mode)) {
			/* same rule as the scan: a link out of the tree is
			 * not shown, so it cannot be followed */
			char real[PATH_MAX];
			size_t rl = strlen(repo_root);

			if (!realpath(child, real) ||
			    strncmp(real, repo_root, rl) ||
			    (real[rl] && real[rl] != '/'))
				continue;
			if (stat(child, &st) < 0)
				continue;
		}
		if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
			continue;
		if (!first)
			fputc(',', o);
		first = 0;
		fputs("{\"name\":", o);
		json_str(o, e->d_name);
		fprintf(o, ",\"type\":\"%s\",\"size\":%ld,\"mtime\":%ld}",
		    S_ISDIR(st.st_mode) ? "dir" :
		    has_suffix(e->d_name, ".md") ? "note" : "file",
		    S_ISDIR(st.st_mode) ? 0L : (long)st.st_size,
		    (long)st.st_mtime);
	}
	closedir(d);
	fputs("]}", o);
	fclose(o);
	send_text(f, "200 OK", "application/json", json, jlen);
	free(json);
}

/* Write a note back to disk.
 *
 * Three guards, none of them optional:
 *   - the path must already exist in the scan, which rules out traversal and
 *     creation by the same argument that protects reads;
 *   - the caller must present the mtime it loaded, so a note changed on disk
 *     since — over SMB, by an editor, by anything — is refused rather than
 *     silently overwritten;
 *   - the new content lands in a temporary file and is renamed into place, so
 *     a failure part way through cannot leave a truncated note.
 */
static void
write_file(FILE *f, const char *rel, long expect_mtime, const char *body, size_t len)
{
	char abs[PATH_MAX], tmp[PATH_MAX];
	struct stat st;
	FILE *o;

	if (readable_abs(rel, abs, sizeof(abs)) < 0) {
		send_text(f, "404 Not Found", "text/plain", "not found", 9);
		return;
	}
	if (stat(abs, &st) < 0) {
		send_text(f, "404 Not Found", "text/plain", "not found", 9);
		return;
	}
	if (expect_mtime && (long)st.st_mtime != expect_mtime) {
		send_text(f, "409 Conflict", "text/plain",
		    "changed on disk since loaded", 28);
		return;
	}

	if ((size_t)snprintf(tmp, sizeof(tmp), "%s.graph-tmp", abs) >= sizeof(tmp)) {
		send_text(f, "400 Bad Request", "text/plain", "bad path", 8);
		return;
	}
	if (!(o = fopen(tmp, "wb"))) {
		send_text(f, "500 Internal Server Error", "text/plain", "cannot write", 12);
		return;
	}
	if (fwrite(body, 1, len, o) != len || fclose(o) != 0) {
		unlink(tmp);
		send_text(f, "500 Internal Server Error", "text/plain", "cannot write", 12);
		return;
	}
	if (rename(tmp, abs) < 0) {
		unlink(tmp);
		send_text(f, "500 Internal Server Error", "text/plain", "cannot replace", 14);
		return;
	}
	if (stat(abs, &st) == 0) {
		char out[64];
		int n = snprintf(out, sizeof(out), "{\"mtime\":%ld,\"size\":%ld}",
		    (long)st.st_mtime, (long)st.st_size);
		send_text(f, "200 OK", "application/json", out, (size_t)n);
	} else {
		send_text(f, "200 OK", "application/json", "{}", 2);
	}
}

static const char *
mime_of(const char *path)
{
	const char *d = strrchr(path, '.');

	if (!d)
		return "application/octet-stream";
	if (!strcasecmp(d, ".png"))  return "image/png";
	if (!strcasecmp(d, ".jpg") || !strcasecmp(d, ".jpeg")) return "image/jpeg";
	if (!strcasecmp(d, ".gif"))  return "image/gif";
	if (!strcasecmp(d, ".webp")) return "image/webp";
	if (!strcasecmp(d, ".svg"))  return "image/svg+xml";
	if (!strcasecmp(d, ".pdf"))  return "application/pdf";
	if (!strcasecmp(d, ".csv"))  return "text/csv; charset=utf-8";
	if (!strcasecmp(d, ".txt") || !strcasecmp(d, ".md"))
		return "text/plain; charset=utf-8";
	return "application/octet-stream";
}

/* Serve a file with its real content type so the browser can display it in
 * place. Same guard as every other read: only paths the scan already found.
 * Streamed rather than slurped: MAX_BODY sizes what a note edit may carry,
 * not what a PDF or a video may weigh, and a 6 MB book must not answer
 * "not found" for being a book. */
static void
send_raw(FILE *f, const char *rel)
{
	char abs[PATH_MAX], buf[8192];
	struct stat st;
	FILE *in;
	size_t n;

	if (readable_abs(rel, abs, sizeof(abs)) < 0) {
		send_text(f, "404 Not Found", "text/plain", "not found", 9);
		return;
	}
	if (stat(abs, &st) < 0 || !S_ISREG(st.st_mode) ||
	    !(in = fopen(abs, "rb"))) {
		const char *msg = "cannot read this file";

		send_text(f, "500 Internal Server Error", "text/plain", msg, strlen(msg));
		return;
	}
	/* An SVG opened by itself is a document that may run script; the
	 * sandbox drops it into an opaque origin, where it can see nothing
	 * of this one. As an <img> it never ran script anyway. */
	send_head_x(f, "200 OK", mime_of(rel), (size_t)st.st_size,
	    strstr(mime_of(rel), "svg") ?
	    "Content-Security-Policy: sandbox\r\n" : "");
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
		if (fwrite(buf, 1, n, f) != n)
			break;
	fclose(in);
}

/* Hand a file to whatever the desktop opens it with, or a directory to the
 * file manager. Same rules as a write: only a path the scan knows, and
 * never something the opener would run rather than show. Safety is an
 * allow-list — a file opens only when its extension is a known viewer
 * type, so a file whose type we don't recognise (or that carries no
 * extension) is an answer of no, not a guess. The opener runs detached
 * with its output discarded, so it can neither block nor talk back into
 * this connection. */
static int
viewer_ext(const char *name)
{
	const char *d = strrchr(name, '.');
	int i;

	if (!d)
		return 0;
	for (i = 0; viewer_exts[i]; i++)
		if (!strcasecmp(d, viewer_exts[i]))
			return 1;
	return 0;
}

static void
open_path(FILE *f, const char *rel)
{
	char abs[PATH_MAX];
	struct stat st;
	pid_t pid;
	int i, isdir;

	if ((i = find_node(rel)) >= 0) {
		if (nodes[i].type == T_MISSING ||
		    join_path(abs, sizeof(abs), repo_root, rel) < 0 ||
		    stat(abs, &st) < 0) {
			send_text(f, "404 Not Found", "text/plain", "not found", 9);
			return;
		}
		isdir = nodes[i].type == T_DIR;
	} else {
		if (!lazy_ok(rel) || lazy_abs(rel, abs, sizeof(abs)) < 0 ||
		    stat(abs, &st) < 0) {
			send_text(f, "404 Not Found", "text/plain", "not found", 9);
			return;
		}
		isdir = S_ISDIR(st.st_mode);
	}
	if (!isdir &&
	    ((st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) || !viewer_ext(rel))) {
		/* Not 403: in this app 401 and 403 mean the token, and the page
		 * answers them with the signed-out sheet. This is a healthy
		 * server declining the file type, which is the file's fault. */
		send_text(f, "415 Unsupported Media Type", "text/plain",
		    "will not open this file type", 28);
		return;
	}
	if (!have_display()) {
		send_text(f, "501 Not Implemented", "text/plain", "no desktop here", 15);
		return;
	}
	if ((pid = fork()) < 0) {
		send_text(f, "500 Internal Server Error", "text/plain", "cannot open", 11);
		return;
	}
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);

		if (fork() > 0)
			_exit(0);
		setsid();
		if (nul >= 0) {
			dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
			if (nul > 2)
				close(nul);
		}
#ifdef __APPLE__
		execlp("open", "open", abs, (char *)NULL);
#else
		execlp("xdg-open", "xdg-open", abs, (char *)NULL);
#endif
		_exit(127);
	}
	waitpid(pid, NULL, 0);
	send_text(f, "200 OK", "application/json", "{\"ok\":true}", 11);
}

/* ---- access ----
 *
 * The server listens on loopback only, but loopback is shared with every
 * other user and program on the machine, and a web page can reach it too.
 * Two checks stand in for the login there is no room for:
 *
 *   - the Host header must name this machine, so a page whose hostname was
 *     pointed at 127.0.0.1 (DNS rebinding) is turned away — as far as the
 *     browser knew, that page was talking to itself;
 *   - every request must carry the token minted at startup, first in the
 *     URL this program prints and opens, then in a cookie it sets from that
 *     visit. Anyone who did not see the URL does not get in.
 *
 * Writes need the custom header on top, which the browser only sends from
 * this origin. */

static void
gen_token(void)
{
	static const char hex[] = "0123456789abcdef";
	unsigned char b[16];
	FILE *r;
	int i;

	if (!(r = fopen("/dev/urandom", "rb")) || fread(b, 1, sizeof(b), r) != sizeof(b))
		die("cannot read /dev/urandom");
	fclose(r);
	for (i = 0; i < 16; i++) {
		token[2 * i] = hex[b[i] >> 4];
		token[2 * i + 1] = hex[b[i] & 15];
	}
	token[32] = '\0';
}

/* Same length and content, in time that does not depend on where they
 * differ, so the token cannot be guessed one character at a time. */
static int
token_ok(const char *s, size_t n)
{
	unsigned d = 0;
	size_t i;

	if (n != 32)
		return 0;
	for (i = 0; i < 32; i++)
		d |= (unsigned char)s[i] ^ (unsigned char)token[i];
	return d == 0;
}

/* "127.0.0.1", "localhost" or "[::1]", with this port or none at all. */
static int
host_ok(const char *h)
{
	const char *colon;
	size_t n;

	while (*h == ' ' || *h == '\t')
		h++;
	n = strcspn(h, " \t\r\n");
	colon = h[0] == '[' ? strchr(h, ']') : NULL;
	colon = colon ? (colon[1] == ':' ? colon + 1 : NULL) : memchr(h, ':', n);
	if (colon) {
		if (atoi(colon + 1) != srv_port)
			return 0;
		n = (size_t)(colon - h);
	}
	return (n == 9 && !strncmp(h, "127.0.0.1", 9)) ||
	    (n == 9 && !strncasecmp(h, "localhost", 9)) ||
	    (n == 5 && !strncmp(h, "[::1]", 5));
}

/* Look for graph_<port>=<token> among the cookies. The name carries the
 * port because cookies ignore ports: several repositories open at once
 * are several servers on one host, each with a token of its own. */
static int
cookie_ok(const char *c)
{
	char name[32];
	size_t nl;
	const char *p;

	nl = (size_t)snprintf(name, sizeof(name), "graph_%d=", srv_port);
	for (p = c; (p = strstr(p, name)); p += nl) {
		if (p != c && p[-1] != ' ' && p[-1] != ';')
			continue;
		if (token_ok(p + nl, strcspn(p + nl, "; \r\n")))
			return 1;
	}
	return 0;
}

static void
handle(int fd)
{
	FILE *f;
	char line[2048], *path, *end, *query, *body = NULL;
	long clen = 0, want_mtime = 0;
	int is_put = 0, guarded = 0, method = 0, host = 0, cookie = 0;
	enum { M_GET = 1, M_PUT, M_POST };
	size_t got = 0;
	struct timeval tv = { 15, 0 };

	/* one connection at a time is served, so one that stalls — a client
	 * that never finishes its request, or never reads the answer — must
	 * not be allowed to hold everyone else */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (!(f = fdopen(fd, "r+"))) {
		close(fd);
		return;
	}
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return;
	}
	if (!strchr(line, '\n')) {
		send_text(f, "414 URI Too Long", "text/plain", "too long", 8);
		fclose(f);
		return;
	}
	if (!strncmp(line, "PUT ", 4)) {
		is_put = 1;
		method = M_PUT;
		path = line + 4;
	} else if (!strncmp(line, "GET ", 4)) {
		method = M_GET;
		path = line + 4;
	} else if (!strncmp(line, "POST ", 5)) {
		method = M_POST;
		path = line + 5;
	} else {
		send_text(f, "405 Method Not Allowed", "text/plain", "unsupported", 11);
		fclose(f);
		return;
	}
	if (!(end = strchr(path, ' '))) {
		fclose(f);
		return;
	}
	*end = '\0';
	if ((query = strchr(path, '?')))
		*query++ = '\0';

	{
		char hdr[2048];

		while (fgets(hdr, sizeof(hdr), f)) {
			if (!strcmp(hdr, "\r\n") || !strcmp(hdr, "\n"))
				break;
			if (!strncasecmp(hdr, "Content-Length:", 15))
				clen = atol(hdr + 15);
			else if (!strncasecmp(hdr, "Host:", 5))
				host = host_ok(hdr + 5);
			else if (!strncasecmp(hdr, "Cookie:", 7))
				cookie = cookie_ok(hdr + 7);
			/* A custom header cannot be sent cross-origin without a
			 * preflight this server never answers, so requiring one
			 * keeps another page on the machine from writing here. */
			else if (!strncasecmp(hdr, "X-Graph-Write:", 14))
				guarded = 1;
		}
	}
	if (!host) {
		send_text(f, "421 Misdirected Request", "text/plain", "wrong host", 10);
		fclose(f);
		return;
	}

	/* the front door: the printed URL sets the cookie and moves on */
	if (method == M_GET && !strcmp(path, "/") && query &&
	    !strncmp(query, "token=", 6)) {
		if (token_ok(query + 6, strcspn(query + 6, "&"))) {
			char extra[160];

			snprintf(extra, sizeof(extra),
			    "Location: /\r\n"
			    "Set-Cookie: graph_%d=%s; Path=/; HttpOnly; SameSite=Strict\r\n",
			    srv_port, token);
			send_head_x(f, "303 See Other", "text/plain", 0, extra);
		} else {
			send_text(f, "403 Forbidden", "text/plain", "bad token", 9);
		}
		fclose(f);
		return;
	}
	if (!cookie) {
		static const char msg[] =
		    "graph: not signed in — open the address that graph display printed\n";
		send_text(f, "401 Unauthorized", "text/plain; charset=utf-8", msg,
		    sizeof(msg) - 1);
		fclose(f);
		return;
	}

	if (method != M_GET) {
		if (!guarded) {
			send_text(f, "403 Forbidden", "text/plain", "missing write header", 20);
			fclose(f);
			return;
		}
		if (clen < 0 || clen > MAX_BODY) {
			send_text(f, "413 Payload Too Large", "text/plain", "too large", 9);
			fclose(f);
			return;
		}
		if (is_put) {
			if (!(body = malloc((size_t)clen + 1))) {
				fclose(f);
				return;
			}
			got = fread(body, 1, (size_t)clen, f);
			body[got] = '\0';
			if (got != (size_t)clen) {
				/* a body cut short must not become the note */
				send_text(f, "400 Bad Request", "text/plain", "short body", 10);
				free(body);
				fclose(f);
				return;
			}
		}
	}

	/* The page itself reads nothing from the repository. */
	if (method == M_GET && !strcmp(path, "/")) {
		/* Embedded as unsigned bytes; it is text all the same. */
		const char *html = (const char *)ui_html;
		size_t n = strlen(html);

		send_head_x(f, "200 OK", "text/html; charset=utf-8",
		    n, PAGE_HEADERS);
		fwrite(html, 1, n, f);
		fclose(f);
		return;
	}

	/* Every request rescans: the filesystem is the source of truth. What
	 * makes that affordable is above — git's ignores and the link cache,
	 * both kept only while the files they came from are unchanged. */
	build();

	if (method == M_POST) {
		if (!strcmp(path, "/api/open") && query && !strncmp(query, "path=", 5)) {
			url_decode(query + 5);
			open_path(f, query + 5);
		} else {
			send_text(f, "404 Not Found", "text/plain", "not found", 9);
		}
		fclose(f);
		return;
	}

	if (is_put) {
		if (!strcmp(path, "/api/file") && query && !strncmp(query, "path=", 5)) {
			char *amp = strchr(query, '&');
			if (amp) {
				*amp = '\0';
				if (!strncmp(amp + 1, "mtime=", 6))
					want_mtime = atol(amp + 7);
			}
			url_decode(query + 5);
			write_file(f, query + 5, want_mtime, body, got);
		} else {
			send_text(f, "404 Not Found", "text/plain", "not found", 9);
		}
		free(body);
		fclose(f);
		return;
	}

	if (!strcmp(path, "/api/graph")) {
		send_graph(f);
	} else if (!strcmp(path, "/api/search")) {
		if (query && !strncmp(query, "q=", 2)) {
			url_decode(query + 2);
			send_search(f, query + 2);
		} else {
			send_text(f, "400 Bad Request", "text/plain", "no query", 8);
		}
	} else if (!strcmp(path, "/api/ls")) {
		if (query && !strncmp(query, "path=", 5)) {
			url_decode(query + 5);
			send_ls(f, query + 5);
		} else {
			send_text(f, "400 Bad Request", "text/plain", "no path", 7);
		}
	} else if (!strcmp(path, "/api/raw")) {
		if (query && !strncmp(query, "path=", 5)) {
			url_decode(query + 5);
			send_raw(f, query + 5);
		} else {
			send_text(f, "400 Bad Request", "text/plain", "no path", 7);
		}
	} else if (!strcmp(path, "/api/file")) {
		if (query && !strncmp(query, "path=", 5)) {
			url_decode(query + 5);
			send_file(f, query + 5);
		} else {
			send_text(f, "400 Bad Request", "text/plain", "no path", 7);
		}
	} else {
		send_text(f, "404 Not Found", "text/plain", "not found", 9);
	}
	fclose(f);
}

/* Bind the loopback port. With tries > 1 a busy port is not an error: walk
 * upwards until one is free, and report which in *port. An explicit --port
 * passes tries = 1, since a port someone asked for by number should not be
 * quietly swapped for another. */
static int
listen_local(int *port, int tries)
{
	struct sockaddr_in a;
	int fd, yes = 1, p = *port, last = p + tries - 1;

	if (last > 65535)
		last = 65535;
	for (;;) {
		if ((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0)
			die("socket: %s", strerror(errno));
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

		memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_port = htons((unsigned short)p);
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

		if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0)
			break;
		if (errno != EADDRINUSE || p >= last) {
			if (tries > 1)
				die("cannot bind 127.0.0.1:%d-%d: %s", *port, last,
				    strerror(errno));
			die("cannot bind 127.0.0.1:%d: %s", p, strerror(errno));
		}
		close(fd);
		p++;
	}
	if (listen(fd, 16) < 0)
		die("listen: %s", strerror(errno));
	*port = p;
	return fd;
}

/* Run a command to completion and return its exit status, 127 if it could
 * not be started. Used from the detached opener, so blocking is fine. */
static int
run(char *const argv[])
{
	pid_t pid;
	int st;

	if ((pid = fork()) < 0)
		return 127;
	if (pid == 0) {
		execvp(argv[0], argv);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st))
		return 127;
	return WEXITSTATUS(st);
}

/* ---- desktop ----
 *
 * The server is the application; what shows it is a detail. In order of
 * preference: the native shell built alongside this binary (Graph.app on
 * macOS, graph-shell on Linux), a Chromium-family browser opened chromeless
 * with --app, the ordinary opener. $BROWSER set means "a browser, this one",
 * skipping the shell as well.
 *
 * With a shell the roles invert: `graph display <path>` only hands the
 * repository to the shell and returns, and the shell runs one server per
 * open repository — its tabs — with --no-open, reading the URL this prints. */

/* True when there is a desktop to draw on at all. */
int
have_display(void)
{
#ifdef __APPLE__
	return 1;
#else
	return getenv("DISPLAY") || getenv("WAYLAND_DISPLAY");
#endif
}

/* Locate the native shell: beside this binary in a build tree or bundle, or
 * under ../libexec/graph next to an installed bin/graph. NULL if absent. */
static const char *
find_shell(char *buf, size_t n)
{
	static const char *const rel[] = {
#ifdef __APPLE__
		"../libexec/graph/Graph.app/Contents/MacOS/graph-shell",
		"Graph.app/Contents/MacOS/graph-shell",
#else
		"graph-shell", "../libexec/graph/graph-shell",
#endif
		NULL
	};
	char exe[PATH_MAX], dir[PATH_MAX], *slash;
	size_t i, n2;
#ifdef __APPLE__
	uint32_t sz = sizeof(exe);

	if (_NSGetExecutablePath(exe, &sz) != 0)
		return NULL;
#else
	ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);

	if (len < 0)
		return NULL;
	exe[len] = '\0';
#endif
	if (!realpath(exe, dir) || !(slash = strrchr(dir, '/')))
		return NULL;
	*slash = '\0';
#ifdef __APPLE__
	/* Inside the bundle, the shell is our sibling; the Linux name is
	 * reused there so it can never collide with graph itself on a
	 * case-insensitive disk. */
	n2 = strlen(dir);
	if (n2 > 15 && !strcmp(dir + n2 - 15, "/Contents/MacOS") &&
	    join_path(buf, n, dir, "graph-shell") == 0 && access(buf, X_OK) == 0)
		return buf;
#else
	(void)n2;
#endif
	for (i = 0; rel[i]; i++) {
		if (join_path(buf, n, dir, rel[i]) < 0)
			continue;
		if (access(buf, X_OK) == 0)
			return buf;
	}
	return NULL;
}

/* Give the shell a repository to show, or with dir NULL just bring it up
 * (it restores its last session or asks). Returns 0 if the shell could not
 * be started, in which case the caller falls back to serving here. */
static int
hand_to_shell(const char *shell, const char *dir)
{
#ifdef __APPLE__
	/* The shell lives in a bundle: go through open(1) so a running
	 * instance receives the folder as a new tab instead of a second
	 * application starting. The bundle is three levels up. */
	char bundle[PATH_MAX], *p;
	int i;

	snprintf(bundle, sizeof(bundle), "%s", shell);
	for (i = 0; i < 3; i++) {
		if (!(p = strrchr(bundle, '/')))
			return 0;
		*p = '\0';
	}
	{
		char *const argv[] = { "open", "-a", bundle, (char *)dir, NULL };
		return run(argv) == 0;
	}
#else
	/* Detached, so the terminal is free and its closing does not take the
	 * window along. GtkApplication makes a second launch forward to the
	 * first and exit 0, so a quick exit is only a failure when the status
	 * says so: 127 for a shell that could not be run at all, 1 for one that
	 * ran and found DISPLAY pointing at nothing. The brief look afterwards
	 * catches both, and the browser takes over. */
	struct timespec ts = { 0, 200 * 1000 * 1000 };
	pid_t pid;
	int st;

	if ((pid = fork()) < 0)
		return 0;
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);

		setsid();
		if (nul >= 0) {
			dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
			if (nul > 2)
				close(nul);
		}
		execl(shell, shell, dir, (char *)NULL);
		_exit(127);
	}
	nanosleep(&ts, NULL);
	if (waitpid(pid, &st, WNOHANG) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) != 0)
		return 0;
	return 1;
#endif
}

/* Every URL handed around below is a loopback address carrying the run
 * token, so one size covers them all. */
#define URL_MAX 96

/* Hand the URL to a browser from a detached child. Chromium-family browsers
 * open a URL chromeless with --app, which lives exactly as long as this
 * server does and leaves nothing installed behind. Without one of those the
 * URL goes to the ordinary opener.
 *
 * Best effort: no browser or a failing one must not take the server down, so
 * every error is swallowed and the URL is printed regardless. */
static void
open_browser(const char *url)
{
	const char *cmd;
	char app[sizeof "--app=" + URL_MAX];
	pid_t pid;
	size_t i;
#ifdef __APPLE__
	static const char *const ids[] = {
		"com.google.Chrome", "org.chromium.Chromium",
		"com.brave.Browser", "com.microsoft.edgemac", NULL
	};
	const char *fallback = "open";
#else
	static const char *const ids[] = {
		"google-chrome", "google-chrome-stable", "chromium",
		"chromium-browser", "brave-browser", "microsoft-edge", NULL
	};
	const char *fallback = "xdg-open";
#endif

	if ((cmd = getenv("BROWSER")) && !*cmd)
		cmd = NULL;
	if ((pid = fork()) < 0)
		return;
	if (pid > 0) {
		waitpid(pid, NULL, 0);	/* the grandchild is what runs */
		return;
	}
	if (fork() > 0)
		_exit(0);
	{
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) {
			dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
			if (nul > 2)
				close(nul);
		}
	}
	if (cmd) {
		execlp(cmd, cmd, url, (char *)NULL);
		_exit(127);
	}
	snprintf(app, sizeof(app), "--app=%s", url);
	for (i = 0; ids[i]; i++) {
#ifdef __APPLE__
		/* -n: a fresh process even if the browser is running; it hands
		 * the window to the running one and exits. -b: by bundle id, so
		 * a missing browser is a clean failure rather than a dialog. */
		char *const argv[] = { "open", "-nb", (char *)ids[i], "--args",
		    app, NULL };
		if (run(argv) == 0)
			_exit(0);
#else
		/* A browser that is not running stays in the foreground, so
		 * this returns only once its window closes. Whatever it exits
		 * with then, it did open; only "not found" moves on. */
		char *const argv[] = { (char *)ids[i], app, NULL };
		if (run(argv) != 127)
			_exit(0);
#endif
	}
	execlp(fallback, fallback, url, (char *)NULL);
	_exit(127);
}

/* Without a path, the repository is the one the working directory sits in,
 * found the way git finds its own; walking up stops at the filesystem root. */
static int
repo_above(char *buf, size_t n)
{
	char *slash;

	if (!getcwd(buf, n))
		return 0;
	for (;;) {
		if (is_graph_repo(buf))
			return 1;
		if (!(slash = strrchr(buf, '/')))
			return 0;
		if (slash == buf) {
			if (buf[1] == '\0')
				return 0;
			buf[1] = '\0';	/* "/" itself, checked once more */
		} else {
			*slash = '\0';
		}
	}
}

int
cmd_display(int argc, char *argv[])
{
	const char *path = NULL, *shell;
	char url[URL_MAX], shellbuf[PATH_MAX];
	int port = 7373, i, srv, fd, notes, launch = 1, tries = 20, bad = 0;
	int follow = 0;
	pid_t parent = getppid();

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--port") && i + 1 < argc) {
			port = atoi(argv[++i]);
			tries = 1;
		}
		else if (!strcmp(argv[i], "--no-open"))
			launch = 0;
		else if (!strcmp(argv[i], "--exit-with-parent"))
			follow = 1;	/* for the shell: die with it, quietly */
		else if (argv[i][0] == '-' || path)
			bad = 1;
		else
			path = argv[i];
	}
	if (bad || port <= 0 || port > 65535) {
		fputs("usage: graph display [path] [--port <port>] [--no-open]\n", stderr);
		return 1;
	}

	/* A browser wants a browser, and a port asked for by number wants a
	 * server here; otherwise the shell, when there is one and a desktop
	 * to put it on. */
	shell = NULL;
	if (launch && tries > 1 && !getenv("BROWSER") && have_display())
		shell = find_shell(shellbuf, sizeof(shellbuf));

	if (path) {
		if (!realpath(path, repo_root))
			die("cannot resolve %s: %s", path, strerror(errno));
	} else if (repo_above(repo_root, sizeof(repo_root))) {
		;
	} else if (shell) {
		/* nothing to point at: the shell knows what was open last */
		if (hand_to_shell(shell, NULL))
			return 0;
		die("not inside a Graph repository; give a path");
	} else {
		die("not inside a Graph repository; give a path");
	}
	if (!is_graph_repo(repo_root))
		die("%s is not a Graph repository", repo_root);

	if (shell && hand_to_shell(shell, repo_root)) {
		printf("%s\n", repo_root);
		return 0;
	}

	signal(SIGPIPE, SIG_IGN);	/* a browser that walks away is not fatal */

	build();
	for (i = 0, notes = 0; i < nnodes; i++)
		if (nodes[i].type == T_NOTE)
			notes++;
	srv = listen_local(&port, tries);
	srv_port = port;
	gen_token();
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/?token=%s", port, token);
	printf("%s\n", repo_root);
	printf("%d notes, %d links — %s\n", notes, nedges, url);
	fflush(stdout);
	if (launch)
		open_browser(url);	/* only once we know the port is ours */

	for (;;) {
		struct pollfd pfd = { srv, POLLIN, 0 };
		int r = poll(&pfd, 1, follow ? 1000 : -1);

		if (follow && getppid() != parent)
			break;	/* the shell is gone; so is the reason to serve */
		if (r < 0 && errno != EINTR)
			break;
		if (r <= 0)
			continue;
		if ((fd = accept(srv, NULL, NULL)) < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			break;
		}
		handle(fd);
	}
	close(srv);
	return 0;
}
