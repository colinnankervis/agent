#include "belief.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(BELIEF_WORLD_SIDE == 800u, "belief world side");
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "map cache is little-endian");

#define BELIEF_PACK_KEEP 64u
#define TOUCH_CAP 160

/* Container packs stay in this process. They are not written to a file. */
struct step_visit;
struct step_node;

struct belief_pack {
	uint64_t object_id;
	uint32_t count;
	uint32_t cap;
	uint64_t item_id[PROTO_MAP6_CARGO_CAP];
	uint32_t item_kind[PROTO_MAP6_CARGO_CAP];
	int32_t item_qty[PROTO_MAP6_CARGO_CAP];
};

struct belief_leaf {
	struct proto_map6_cell *cells;
	struct proto_map_object objects[PROTO_MAP6_OBJECT_CAP];
	uint16_t name_len[PROTO_MAP6_OBJECT_CAP];
	char name[PROTO_MAP6_OBJECT_CAP][PROTO_VIEW_NAME_MAX + 1];
	uint32_t object_count;
	int dirty;
	uint64_t epoch;
};

struct belief_cache {
	pthread_mutex_t mu;
	pthread_mutex_t store_mu;
	int refs;
	struct belief_leaf **slots;
	uint8_t *drop;
	char root[PATH_MAX];
	char agent[64];
	char caste[64];
	char leaf_dir[PATH_MAX];
	uint16_t side;
	uint16_t leaves_wide;
	uint16_t leaf_count;
	uint32_t width;
	uint32_t height;
	uint64_t world_gen;
	uint64_t watermark;
	uint64_t clock;
	int prepared;
	int ready;
	int known_gen;
	int have_grid;
	struct belief_pack packs[BELIEF_PACK_KEEP];
	uint32_t pack_n;
	struct step_visit *step_tab;
	struct step_node *step_q;
};

static void free_step_bufs(struct belief_cache *map)
{
	free(map->step_tab);
	free(map->step_q);
	map->step_tab = NULL;
	map->step_q = NULL;
}

static int alloc_step_bufs(struct belief_cache *map);

struct touch_set {
	uint32_t id[TOUCH_CAP];
	int n;
	int overflow;
};

/* 28 bytes, little-endian, no padding. Not a MAP6 file. */
struct __attribute__((packed)) map_cache_hdr {
	char magic[4];
	uint32_t index;
	uint32_t side;
	uint32_t leaves_wide;
	uint32_t object_count;
	uint64_t world_gen;
};

/* 40-byte object, name_len, zero, 32 name bytes. */
struct __attribute__((packed)) map_cache_obj {
	struct proto_map_object obj;
	uint16_t name_len;
	uint16_t reserved;
	char name[PROTO_VIEW_NAME_MAX];
};

struct leaf_snap {
	uint32_t index;
	uint64_t epoch;
	uint64_t world_gen;
	int ok;
	struct belief_leaf *leaf;
};

_Static_assert(sizeof(struct map_cache_hdr) == 28u, "map cache header");
_Static_assert(sizeof(struct map_cache_obj) == 76u, "map cache object");
_Static_assert(PROTO_VIEW_NAME_MAX == 32u, "map cache name");

static int32_t wrap_axis(int32_t v, int32_t world)
{
	if (world <= 0)
		return v;
	v %= world;
	if (v < 0)
		v += world;
	return v;
}

static int on_map(const struct belief_cache *map, int32_t x, int32_t y)
{
	return x >= 0 && y >= 0 && (uint32_t)x < map->width && (uint32_t)y < map->height;
}

static int in_window(int32_t x, int32_t y, int32_t origin_x, int32_t origin_y, int32_t world)
{
	int32_t dx = wrap_axis(x - origin_x, world);
	int32_t dy = wrap_axis(y - origin_y, world);

	return dx >= 0 && dx < (int32_t)PROTO_VIEW6_SIDE && dy >= 0 &&
	       dy < (int32_t)PROTO_VIEW6_SIDE;
}

static int split_cell(const struct belief_cache *map, int32_t x, int32_t y, int32_t *wx,
		      int32_t *wy, uint32_t *index, uint32_t *lx, uint32_t *ly)
{
	int32_t sx;
	int32_t sy;

	if (map->side == 0 || map->width == 0 || map->height == 0)
		return -1;
	sx = wrap_axis(x, (int32_t)map->width);
	sy = wrap_axis(y, (int32_t)map->height);
	if (wx != NULL)
		*wx = sx;
	if (wy != NULL)
		*wy = sy;
	if (lx != NULL)
		*lx = (uint32_t)(sx % (int32_t)map->side);
	if (ly != NULL)
		*ly = (uint32_t)(sy % (int32_t)map->side);
	if (index != NULL) {
		*index = (uint32_t)(sy / (int32_t)map->side) * map->leaves_wide +
			 (uint32_t)(sx / (int32_t)map->side);
		if (*index >= map->leaf_count)
			return -1;
	}
	return 0;
}

static struct proto_map6_cell *cell_ptr(struct belief_cache *map, int32_t x, int32_t y)
{
	int32_t wx;
	int32_t wy;
	uint32_t index;
	uint32_t lx;
	uint32_t ly;
	struct belief_leaf *leaf;

	if (split_cell(map, x, y, &wx, &wy, &index, &lx, &ly) != 0)
		return NULL;
	leaf = map->slots[index];
	if (leaf == NULL)
		return NULL;
	return &leaf->cells[(size_t)ly * map->side + lx];
}

static void free_leaf(struct belief_leaf *leaf)
{
	if (leaf == NULL)
		return;
	free(leaf->cells);
	free(leaf);
}

static void mark_leaf(struct belief_cache *map, struct belief_leaf *leaf)
{
	if (leaf == NULL)
		return;
	map->clock++;
	leaf->epoch = map->clock;
	leaf->dirty = 1;
}

static struct belief_leaf *ensure_leaf(struct belief_cache *map, uint32_t index)
{
	struct belief_leaf *leaf;
	size_t n;

	if (index >= map->leaf_count)
		return NULL;
	if (map->slots[index] != NULL) {
		map->drop[index] = 0;
		return map->slots[index];
	}
	leaf = calloc(1, sizeof *leaf);
	if (leaf == NULL)
		return NULL;
	n = (size_t)map->side * (size_t)map->side;
	leaf->cells = calloc(n, sizeof *leaf->cells);
	if (leaf->cells == NULL) {
		free(leaf);
		return NULL;
	}
	map->slots[index] = leaf;
	map->drop[index] = 0;
	return leaf;
}

static void wipe_packs(struct belief_cache *map)
{
	memset(map->packs, 0, sizeof map->packs);
	map->pack_n = 0;
}

static void abandon_grid(struct belief_cache *map)
{
	uint32_t i;

	if (map->slots != NULL) {
		for (i = 0; i < map->leaf_count; i++)
			free_leaf(map->slots[i]);
	}
	free(map->slots);
	free(map->drop);
	map->slots = NULL;
	map->drop = NULL;
	free_step_bufs(map);
	map->leaf_count = 0;
	map->side = 0;
	map->leaves_wide = 0;
	map->width = 0;
	map->height = 0;
	map->world_gen = 0;
	map->watermark = 0;
	map->known_gen = 0;
	map->ready = 0;
	map->have_grid = 0;
	map->leaf_dir[0] = '\0';
	wipe_packs(map);
}

static void note_touch(struct touch_set *set, uint32_t index)
{
	int i;

	if (set == NULL || set->overflow)
		return;
	for (i = 0; i < set->n; i++) {
		if (set->id[i] == index)
			return;
	}
	if (set->n >= TOUCH_CAP) {
		set->overflow = 1;
		return;
	}
	set->id[set->n++] = index;
}

static int leaf_blank(const struct belief_leaf *leaf, uint16_t side)
{
	size_t n;
	size_t i;

	if (leaf->object_count != 0)
		return 0;
	n = (size_t)side * (size_t)side;
	for (i = 0; i < n; i++) {
		if (leaf->cells[i].terrain_id != 0)
			return 0;
	}
	return 1;
}

static void release_if_blank(struct belief_cache *map, uint32_t index)
{
	struct belief_leaf *leaf;

	if (map->slots == NULL || index >= map->leaf_count)
		return;
	leaf = map->slots[index];
	if (leaf == NULL || !leaf_blank(leaf, map->side))
		return;
	free_leaf(leaf);
	map->slots[index] = NULL;
	map->drop[index] = 1;
}

static void finish_stamp(struct belief_cache *map, const struct touch_set *set)
{
	uint32_t i;

	if (set->overflow) {
		for (i = 0; i < map->leaf_count; i++)
			release_if_blank(map, i);
		return;
	}
	for (i = 0; i < (uint32_t)set->n; i++)
		release_if_blank(map, set->id[i]);
}

static void clear_leaves(struct belief_cache *map, uint64_t world_gen)
{
	uint32_t i;

	for (i = 0; i < map->leaf_count; i++) {
		free_leaf(map->slots[i]);
		map->slots[i] = NULL;
		map->drop[i] = 0;
	}
	wipe_packs(map);
	map->watermark = 0;
	map->world_gen = world_gen;
	map->known_gen = 1;
}

static void destroy_cache(struct belief_cache *map)
{
	abandon_grid(map);
	pthread_mutex_destroy(&map->mu);
	pthread_mutex_destroy(&map->store_mu);
	free(map);
}

struct belief_cache *belief_cache_new(void)
{
	struct belief_cache *map;

	map = calloc(1, sizeof *map);
	if (map == NULL)
		return NULL;
	if (pthread_mutex_init(&map->mu, NULL) != 0) {
		free(map);
		return NULL;
	}
	if (pthread_mutex_init(&map->store_mu, NULL) != 0) {
		pthread_mutex_destroy(&map->mu);
		free(map);
		return NULL;
	}
	map->refs = 1;
	return map;
}

void belief_cache_retain(struct belief_cache *map)
{
	if (map == NULL)
		return;
	pthread_mutex_lock(&map->mu);
	map->refs++;
	pthread_mutex_unlock(&map->mu);
}

void belief_cache_free(struct belief_cache *map)
{
	int dead;

	if (map == NULL)
		return;
	pthread_mutex_lock(&map->mu);
	if (map->refs > 0)
		map->refs--;
	dead = map->refs == 0;
	pthread_mutex_unlock(&map->mu);
	if (dead)
		destroy_cache(map);
}

static int name_part_ok(const char *s, size_t cap)
{
	if (s == NULL || s[0] == '\0' || strlen(s) >= cap)
		return 0;
	if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
		return 0;
	if (strchr(s, '/') != NULL)
		return 0;
	return 1;
}

int belief_cache_prepare(struct belief_cache *map, const char *root, const char *agent,
			 const char *caste)
{
	if (map == NULL || !name_part_ok(agent, sizeof map->agent) ||
	    !name_part_ok(caste, sizeof map->caste))
		return -1;
	if (root == NULL || root[0] == '\0')
		root = ".";
	if (strlen(root) >= sizeof map->root)
		return -1;
	pthread_mutex_lock(&map->mu);
	if (map->have_grid) {
		pthread_mutex_unlock(&map->mu);
		return -1;
	}
	memcpy(map->root, root, strlen(root) + 1);
	memcpy(map->agent, agent, strlen(agent) + 1);
	memcpy(map->caste, caste, strlen(caste) + 1);
	map->prepared = 1;
	pthread_mutex_unlock(&map->mu);
	return 0;
}

static int grid_fields_ok(uint16_t leaves_wide, uint16_t side, uint16_t leaf_count,
			  uint16_t reserved, const uint8_t *name, uint8_t name_len)
{
	uint32_t wide;
	uint64_t world;

	if (reserved != 0 || side == 0 || side > PROTO_MAP6_SIDE_MAX || leaves_wide == 0)
		return 0;
	wide = leaves_wide;
	if ((uint64_t)wide * (uint64_t)wide != (uint64_t)leaf_count)
		return 0;
	world = (uint64_t)side * (uint64_t)wide;
	if (world == 0 || world > (uint64_t)INT32_MAX)
		return 0;
	return proto_store_name_ok(name, name_len);
}

static void copy_path(char *dst, size_t cap, const char *src)
{
	size_t n;

	if (dst == NULL || cap == 0)
		return;
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	n = strlen(src);
	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static int read_full(int fd, void *dst, size_t n)
{
	uint8_t *p = dst;

	while (n > 0) {
		ssize_t got = read(fd, p, n);

		if (got < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (got == 0)
			return -1;
		p += got;
		n -= (size_t)got;
	}
	return 0;
}

static int write_full(int fd, const void *src, size_t n)
{
	const uint8_t *p = src;

	while (n > 0) {
		ssize_t put = write(fd, p, n);

		if (put < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (put == 0)
			return -1;
		p += put;
		n -= (size_t)put;
	}
	return 0;
}

static int mkdir_one(char *path)
{
	struct stat st;

	if (mkdir(path, 0700) == 0) {
		if (chmod(path, 0700) != 0)
			return -1;
		return 0;
	}
	if (errno != EEXIST)
		return -1;
	if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
		return -1;
	return 0;
}

static int mkdir_p(char *path)
{
	size_t n;
	size_t i;

	if (path == NULL || path[0] == '\0')
		return -1;
	n = strlen(path);
	for (i = 1; i < n; i++) {
		if (path[i] != '/')
			continue;
		path[i] = '\0';
		if (path[0] != '\0' && mkdir_one(path) != 0) {
			path[i] = '/';
			return -1;
		}
		path[i] = '/';
	}
	return mkdir_one(path);
}

static int fsync_dir(const char *dir)
{
	int dfd;

	dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd < 0)
		return -1;
	if (fsync(dfd) != 0) {
		close(dfd);
		return -1;
	}
	close(dfd);
	return 0;
}

static int path_join(const char *dir, uint32_t index, char *dst, size_t cap)
{
	int n;

	n = snprintf(dst, cap, "%s/%u.str", dir, index);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	return 0;
}

static int parse_leaf_name(const char *name, uint32_t *index)
{
	const char *p;
	uint32_t n = 0;

	if (name == NULL || index == NULL)
		return -1;
	if (name[0] == '0') {
		if (strcmp(name, "0.str") != 0)
			return -1;
		*index = 0;
		return 0;
	}
	if (name[0] < '1' || name[0] > '9')
		return -1;
	p = name;
	while (*p >= '0' && *p <= '9') {
		uint32_t digit = (uint32_t)(*p - '0');

		if (n > (UINT32_MAX - digit) / 10u)
			return -1;
		n = n * 10u + digit;
		p++;
	}
	if (strcmp(p, ".str") != 0)
		return -1;
	*index = n;
	return 0;
}

static int load_leaf_file(struct belief_cache *map, uint32_t index, const char *path,
			  char *bad_path, size_t bad_cap)
{
	struct map_cache_hdr hdr;
	struct stat st;
	struct belief_leaf *leaf = NULL;
	size_t cells_n;
	size_t expect;
	uint32_t i;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		if (fd >= 0)
			close(fd);
		copy_path(bad_path, bad_cap, path);
		return -1;
	}
	if (read_full(fd, &hdr, sizeof hdr) != 0 || memcmp(hdr.magic, "MC02", 4) != 0 ||
	    hdr.index != index || hdr.side != map->side || hdr.leaves_wide != map->leaves_wide ||
	    hdr.object_count > PROTO_MAP6_OBJECT_CAP) {
		close(fd);
		copy_path(bad_path, bad_cap, path);
		return -1;
	}
	cells_n = (size_t)map->side * (size_t)map->side * sizeof(struct proto_map6_cell);
	expect = sizeof hdr + cells_n + (size_t)hdr.object_count * sizeof(struct map_cache_obj);
	if (st.st_size < 0 || (uint64_t)st.st_size != (uint64_t)expect) {
		close(fd);
		copy_path(bad_path, bad_cap, path);
		return -1;
	}
	if (hdr.world_gen != map->world_gen) {
		close(fd);
		return 1;
	}
	leaf = calloc(1, sizeof *leaf);
	if (leaf == NULL) {
		close(fd);
		return -3;
	}
	leaf->cells = calloc((size_t)map->side * (size_t)map->side, sizeof *leaf->cells);
	if (leaf->cells == NULL) {
		free_leaf(leaf);
		close(fd);
		return -3;
	}
	if (read_full(fd, leaf->cells, cells_n) != 0) {
		free_leaf(leaf);
		close(fd);
		copy_path(bad_path, bad_cap, path);
		return -1;
	}
	for (i = 0; i < (uint32_t)(cells_n / sizeof(struct proto_map6_cell)); i++) {
		if (leaf->cells[i].watermark > map->watermark)
			map->watermark = leaf->cells[i].watermark;
	}
	for (i = 0; i < hdr.object_count; i++) {
		struct map_cache_obj rec;
		uint32_t got;

		if (read_full(fd, &rec, sizeof rec) != 0 || rec.reserved != 0 ||
		    rec.name_len > PROTO_VIEW_NAME_MAX ||
		    split_cell(map, rec.obj.x, rec.obj.y, NULL, NULL, &got, NULL, NULL) != 0 ||
		    got != index) {
			free_leaf(leaf);
			close(fd);
			copy_path(bad_path, bad_cap, path);
			return -1;
		}
		leaf->objects[i] = rec.obj;
		leaf->name_len[i] = rec.name_len;
		if (rec.name_len != 0)
			memcpy(leaf->name[i], rec.name, rec.name_len);
	}
	leaf->object_count = hdr.object_count;
	leaf->dirty = 0;
	leaf->epoch = 0;
	close(fd);
	free_leaf(map->slots[index]);
	map->slots[index] = leaf;
	map->drop[index] = 0;
	return 0;
}

static int load_leaf_dir(struct belief_cache *map, char *bad_path, size_t bad_cap)
{
	DIR *dir;
	struct dirent *ent;

	dir = opendir(map->leaf_dir);
	if (dir == NULL) {
		if (errno == ENOENT)
			return 0;
		copy_path(bad_path, bad_cap, map->leaf_dir);
		return -1;
	}
	errno = 0;
	while ((ent = readdir(dir)) != NULL) {
		uint32_t index;
		char path[PATH_MAX];
		int n;

		if (parse_leaf_name(ent->d_name, &index) != 0 || index >= map->leaf_count)
			continue;
		n = snprintf(path, sizeof path, "%s/%s", map->leaf_dir, ent->d_name);
		if (n < 0 || (size_t)n >= sizeof path) {
			copy_path(bad_path, bad_cap, map->leaf_dir);
			closedir(dir);
			return -1;
		}
		n = load_leaf_file(map, index, path, bad_path, bad_cap);
		if (n == -3) {
			closedir(dir);
			return -3;
		}
		if (n < 0) {
			closedir(dir);
			return -1;
		}
		errno = 0;
	}
	if (errno != 0) {
		copy_path(bad_path, bad_cap, map->leaf_dir);
		closedir(dir);
		return -1;
	}
	closedir(dir);
	return 0;
}

int belief_cache_open_grid(struct belief_cache *map, uint16_t leaves_wide, uint16_t side,
			   uint16_t leaf_count, uint16_t reserved, uint64_t world_gen,
			   const uint8_t *name, uint8_t name_len, char *bad_path, size_t bad_cap)
{
	char dir[PATH_MAX];
	int n;
	int rc;

	if (!grid_fields_ok(leaves_wide, side, leaf_count, reserved, name, name_len))
		return -1;
	if (map == NULL)
		return 0;
	pthread_mutex_lock(&map->mu);
	if (map->have_grid || !map->prepared) {
		pthread_mutex_unlock(&map->mu);
		return -1;
	}
	n = snprintf(dir, sizeof dir, "%s/agents/%s/castes/%s/map_cache/%.*s/leaf", map->root,
		     map->agent, map->caste, (int)name_len, (const char *)name);
	if (n < 0 || (size_t)n >= sizeof dir || (size_t)n + 20u >= sizeof dir) {
		pthread_mutex_unlock(&map->mu);
		return -1;
	}
	map->slots = calloc(leaf_count, sizeof *map->slots);
	map->drop = calloc(leaf_count, 1);
	if (map->slots == NULL || map->drop == NULL || alloc_step_bufs(map) != 0) {
		abandon_grid(map);
		pthread_mutex_unlock(&map->mu);
		return -3;
	}
	memcpy(map->leaf_dir, dir, (size_t)n + 1);
	map->side = side;
	map->leaves_wide = leaves_wide;
	map->leaf_count = leaf_count;
	map->width = (uint32_t)side * (uint32_t)leaves_wide;
	map->height = map->width;
	map->world_gen = world_gen;
	map->known_gen = 1;
	map->watermark = 0;
	rc = load_leaf_dir(map, bad_path, bad_cap);
	if (rc != 0) {
		abandon_grid(map);
		pthread_mutex_unlock(&map->mu);
		return rc == -3 ? -3 : -2;
	}
	map->have_grid = 1;
	map->ready = 1;
	pthread_mutex_unlock(&map->mu);
	return 0;
}

static struct belief_leaf *clone_leaf(const struct belief_leaf *src, uint16_t side)
{
	struct belief_leaf *dst;
	size_t n;

	dst = calloc(1, sizeof *dst);
	if (dst == NULL)
		return NULL;
	n = (size_t)side * (size_t)side;
	dst->cells = calloc(n, sizeof *dst->cells);
	if (dst->cells == NULL) {
		free(dst);
		return NULL;
	}
	memcpy(dst->cells, src->cells, n * sizeof *dst->cells);
	memcpy(dst->objects, src->objects, src->object_count * sizeof dst->objects[0]);
	memcpy(dst->name_len, src->name_len, src->object_count * sizeof dst->name_len[0]);
	memcpy(dst->name, src->name, src->object_count * sizeof dst->name[0]);
	dst->object_count = src->object_count;
	return dst;
}

static int write_leaf(const char *dir, uint16_t side, uint16_t wide, uint64_t world_gen,
		      uint32_t index, const struct belief_leaf *leaf, const char *path)
{
	struct map_cache_hdr hdr;
	char tmp[PATH_MAX];
	size_t cells_n;
	uint32_t i;
	int fd = -1;
	int rc = -1;
	int n;

	n = snprintf(tmp, sizeof tmp, "%s.tmp", path);
	if (n < 0 || (size_t)n >= sizeof tmp)
		return -1;
	memset(&hdr, 0, sizeof hdr);
	memcpy(hdr.magic, "MC02", 4);
	hdr.index = index;
	hdr.side = side;
	hdr.leaves_wide = wide;
	hdr.object_count = leaf->object_count;
	hdr.world_gen = world_gen;
	if (hdr.object_count > PROTO_MAP6_OBJECT_CAP)
		return -1;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	if (fchmod(fd, 0600) != 0)
		goto out;
	cells_n = (size_t)side * (size_t)side * sizeof(struct proto_map6_cell);
	if (write_full(fd, &hdr, sizeof hdr) != 0 || write_full(fd, leaf->cells, cells_n) != 0)
		goto out;
	for (i = 0; i < leaf->object_count; i++) {
		struct map_cache_obj rec;

		memset(&rec, 0, sizeof rec);
		rec.obj = leaf->objects[i];
		rec.name_len = leaf->name_len[i];
		if (rec.name_len > PROTO_VIEW_NAME_MAX)
			goto out;
		if (rec.name_len != 0)
			memcpy(rec.name, leaf->name[i], rec.name_len);
		if (write_full(fd, &rec, sizeof rec) != 0)
			goto out;
	}
	if (fsync(fd) != 0)
		goto out;
	rc = 0;
out:
	if (fd >= 0)
		close(fd);
	if (rc != 0) {
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	if (fsync_dir(dir) != 0)
		return -1;
	return 0;
}

static void note_unwritten(const char *path)
{
	fprintf(stderr, "agent: map cache %s was not written\n", path != NULL ? path : "");
}

static void free_snaps(struct leaf_snap *snaps, uint32_t n)
{
	uint32_t i;

	if (snaps == NULL)
		return;
	for (i = 0; i < n; i++)
		free_leaf(snaps[i].leaf);
	free(snaps);
}

int belief_cache_store(struct belief_cache *map)
{
	struct leaf_snap *snaps = NULL;
	uint32_t *drops = NULL;
	char dir[PATH_MAX];
	char path[PATH_MAX];
	uint32_t nsnaps = 0;
	uint32_t ndrops = 0;
	uint32_t dirty_n = 0;
	uint32_t i;
	uint16_t side = 0;
	uint16_t wide = 0;
	int dropping = 0;
	int failed = 0;
	int did = 0;

	if (map == NULL)
		return 1;
	pthread_mutex_lock(&map->store_mu);
	pthread_mutex_lock(&map->mu);
	if (!map->have_grid) {
		pthread_mutex_unlock(&map->mu);
		pthread_mutex_unlock(&map->store_mu);
		return 1;
	}
	for (i = 0; i < map->leaf_count; i++) {
		if (map->slots[i] != NULL && map->slots[i]->dirty)
			dirty_n++;
		if (map->drop[i])
			dropping = 1;
	}
	if (dirty_n == 0 && !dropping) {
		pthread_mutex_unlock(&map->mu);
		pthread_mutex_unlock(&map->store_mu);
		return 1;
	}
	memcpy(dir, map->leaf_dir, strlen(map->leaf_dir) + 1);
	side = map->side;
	wide = map->leaves_wide;
	if (dirty_n > 0) {
		snaps = calloc(dirty_n, sizeof *snaps);
		if (snaps == NULL) {
			pthread_mutex_unlock(&map->mu);
			pthread_mutex_unlock(&map->store_mu);
			return -1;
		}
		for (i = 0; i < map->leaf_count; i++) {
			struct belief_leaf *leaf = map->slots[i];

			if (leaf == NULL || !leaf->dirty)
				continue;
			snaps[nsnaps].leaf = clone_leaf(leaf, side);
			if (snaps[nsnaps].leaf == NULL) {
				free_snaps(snaps, nsnaps);
				pthread_mutex_unlock(&map->mu);
				pthread_mutex_unlock(&map->store_mu);
				return -1;
			}
			snaps[nsnaps].index = i;
			snaps[nsnaps].epoch = leaf->epoch;
			snaps[nsnaps].world_gen = map->world_gen;
			nsnaps++;
		}
	}
	pthread_mutex_unlock(&map->mu);

	if (nsnaps > 0) {
		char made[PATH_MAX];

		memcpy(made, dir, strlen(dir) + 1);
		if (mkdir_p(made) != 0) {
			for (i = 0; i < nsnaps; i++) {
				if (path_join(dir, snaps[i].index, path, sizeof path) != 0)
					note_unwritten(dir);
				else
					note_unwritten(path);
			}
			failed = 1;
		} else {
			for (i = 0; i < nsnaps; i++) {
				path[0] = '\0';
				if (path_join(dir, snaps[i].index, path, sizeof path) != 0 ||
				    write_leaf(dir, side, wide, snaps[i].world_gen, snaps[i].index,
					       snaps[i].leaf, path) != 0) {
					note_unwritten(path[0] != '\0' ? path : dir);
					failed = 1;
					continue;
				}
				snaps[i].ok = 1;
				did = 1;
			}
		}
	}

	pthread_mutex_lock(&map->mu);
	for (i = 0; i < nsnaps; i++) {
		struct belief_leaf *leaf;

		if (!snaps[i].ok || snaps[i].index >= map->leaf_count)
			continue;
		leaf = map->slots[snaps[i].index];
		if (leaf == NULL || leaf->epoch != snaps[i].epoch ||
		    map->world_gen != snaps[i].world_gen)
			continue;
		leaf->dirty = 0;
		map->drop[snaps[i].index] = 0;
	}
	dropping = 0;
	for (i = 0; i < map->leaf_count; i++) {
		if (map->drop[i] && map->slots[i] == NULL)
			dropping++;
	}
	if (dropping > 0) {
		drops = calloc(dropping, sizeof *drops);
		if (drops == NULL) {
			failed = 1;
		} else {
			for (i = 0; i < map->leaf_count; i++) {
				if (!map->drop[i] || map->slots[i] != NULL)
					continue;
				drops[ndrops++] = i;
			}
		}
	}
	memcpy(dir, map->leaf_dir, strlen(map->leaf_dir) + 1);
	pthread_mutex_unlock(&map->mu);

	for (i = 0; i < ndrops; i++) {
		if (path_join(dir, drops[i], path, sizeof path) != 0) {
			note_unwritten(dir);
			failed = 1;
			drops[i] = UINT32_MAX;
			continue;
		}
		if (unlink(path) != 0 && errno != ENOENT) {
			note_unwritten(path);
			failed = 1;
			drops[i] = UINT32_MAX;
			continue;
		}
		did = 1;
	}
	if (ndrops > 0 && fsync_dir(dir) != 0 && errno != ENOENT) {
		note_unwritten(dir);
		failed = 1;
	}

	pthread_mutex_lock(&map->mu);
	for (i = 0; i < ndrops; i++) {
		uint32_t index = drops[i];

		if (index >= map->leaf_count)
			continue;
		if (map->drop[index] && map->slots[index] == NULL)
			map->drop[index] = 0;
	}
	pthread_mutex_unlock(&map->mu);
	free_snaps(snaps, nsnaps);
	free(drops);
	pthread_mutex_unlock(&map->store_mu);
	if (failed)
		return -1;
	return did ? 0 : 1;
}

int belief_cache_ready(const struct belief_cache *map)
{
	int ready;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	ready = map->ready;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return ready;
}

uint32_t belief_cache_width(const struct belief_cache *map)
{
	uint32_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->width;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

uint32_t belief_cache_height(const struct belief_cache *map)
{
	uint32_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->height;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

uint64_t belief_cache_world_gen(const struct belief_cache *map)
{
	uint64_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->world_gen;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

uint64_t belief_cache_watermark(const struct belief_cache *map)
{
	uint64_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->watermark;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

void belief_cache_axes(const struct belief_cache *map, uint16_t *side, uint16_t *wide)
{
	uint16_t s = (uint16_t)BELIEF_LEAF_SIDE;
	uint16_t w = (uint16_t)BELIEF_LEAVES_WIDE;

	if (map != NULL) {
		pthread_mutex_lock((pthread_mutex_t *)&map->mu);
		if (map->have_grid) {
			s = map->side;
			w = map->leaves_wide;
		}
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	}
	if (side != NULL)
		*side = s;
	if (wide != NULL)
		*wide = w;
}

static void remove_object(struct belief_cache *map, struct belief_leaf *leaf, uint32_t slot)
{
	uint32_t last;

	if (leaf == NULL || slot >= leaf->object_count)
		return;
	last = leaf->object_count - 1u;
	if (slot != last) {
		leaf->objects[slot] = leaf->objects[last];
		leaf->name_len[slot] = leaf->name_len[last];
		memcpy(leaf->name[slot], leaf->name[last], sizeof leaf->name[slot]);
	}
	memset(&leaf->objects[last], 0, sizeof leaf->objects[last]);
	leaf->name_len[last] = 0;
	memset(leaf->name[last], 0, sizeof leaf->name[last]);
	leaf->object_count = last;
	mark_leaf(map, leaf);
}

static int locate_object(const struct belief_cache *map, uint64_t object_id, uint32_t *leaf_index,
			 uint32_t *slot)
{
	uint32_t i;
	uint32_t o;

	for (i = 0; i < map->leaf_count; i++) {
		struct belief_leaf *leaf = map->slots[i];

		if (leaf == NULL)
			continue;
		for (o = 0; o < leaf->object_count; o++) {
			if (leaf->objects[o].object_id != object_id)
				continue;
			if (leaf_index != NULL)
				*leaf_index = i;
			if (slot != NULL)
				*slot = o;
			return 1;
		}
	}
	return 0;
}

static void copy_name(struct belief_leaf *leaf, uint32_t slot, const char *text, uint16_t text_n)
{
	if (text_n > PROTO_VIEW_NAME_MAX)
		text_n = 0;
	leaf->name_len[slot] = text_n;
	memset(leaf->name[slot], 0, sizeof leaf->name[slot]);
	if (text_n != 0 && text != NULL)
		memcpy(leaf->name[slot], text, text_n);
}

static int place_object(struct belief_cache *map, const struct proto_map_object *obj,
			const char *text, uint16_t text_n, int *stored, uint32_t *index,
			int *moved, uint32_t *old_index)
{
	struct proto_map_object copy;
	struct belief_leaf *leaf;
	uint32_t dest;
	uint32_t found_leaf = 0;
	uint32_t found_slot = 0;
	int found;

	if (stored != NULL)
		*stored = 0;
	if (moved != NULL)
		*moved = 0;
	copy = *obj;
	if (split_cell(map, copy.x, copy.y, &copy.x, &copy.y, &dest, NULL, NULL) != 0)
		return -1;
	found = locate_object(map, copy.object_id, &found_leaf, &found_slot);
	if (found && found_leaf == dest) {
		leaf = map->slots[dest];
		leaf->objects[found_slot] = copy;
		copy_name(leaf, found_slot, text, text_n);
		mark_leaf(map, leaf);
		if (stored != NULL)
			*stored = 1;
		if (index != NULL)
			*index = dest;
		return 0;
	}
	leaf = map->slots[dest];
	if (leaf != NULL && leaf->object_count >= PROTO_MAP6_OBJECT_CAP)
		return 0;
	if (found) {
		remove_object(map, map->slots[found_leaf], found_slot);
		if (moved != NULL)
			*moved = 1;
		if (old_index != NULL)
			*old_index = found_leaf;
	}
	leaf = ensure_leaf(map, dest);
	if (leaf == NULL)
		return -1;
	copy_name(leaf, leaf->object_count, text, text_n);
	leaf->objects[leaf->object_count] = copy;
	leaf->object_count++;
	mark_leaf(map, leaf);
	if (stored != NULL)
		*stored = 1;
	if (index != NULL)
		*index = dest;
	return 0;
}

static int store_cell(struct belief_cache *map, struct proto_map6_cell *cell, int *wrote,
		      uint32_t *index)
{
	struct belief_leaf *leaf;
	struct proto_map6_cell *slot;
	uint32_t at;
	uint32_t lx;
	uint32_t ly;
	int32_t x;
	int32_t y;

	if (wrote != NULL)
		*wrote = 0;
	if (split_cell(map, cell->x, cell->y, &x, &y, &at, &lx, &ly) != 0)
		return -1;
	cell->x = x;
	cell->y = y;
	leaf = map->slots[at];
	slot = leaf != NULL ? &leaf->cells[(size_t)ly * map->side + lx] : NULL;
	if (cell->terrain_id == 0)
		return 0;
	if (leaf == NULL) {
		leaf = ensure_leaf(map, at);
		if (leaf == NULL)
			return -1;
		slot = &leaf->cells[(size_t)ly * map->side + lx];
	}
	*slot = *cell;
	if (cell->watermark > map->watermark)
		map->watermark = cell->watermark;
	mark_leaf(map, leaf);
	if (wrote != NULL)
		*wrote = 1;
	if (index != NULL)
		*index = at;
	return 0;
}

/* 1 when this stamp does not view the cell. Terrain 0 is fog.
 * A cell absent from the stamp was not viewed. Remembered objects
 * stay until a stamp brings non-zero terrain and omits them.
 */
static int terrain_kept(const struct belief_cache *map, const struct proto_map6_cell *cells,
			uint32_t ncells, int32_t x, int32_t y)
{
	int saw = 0;
	uint32_t terrain = 0;
	uint32_t i;

	if (cells == NULL || ncells == 0)
		return 1;
	for (i = 0; i < ncells; i++) {
		int32_t cx = wrap_axis(cells[i].x, (int32_t)map->width);
		int32_t cy = wrap_axis(cells[i].y, (int32_t)map->height);

		if (cx != x || cy != y)
			continue;
		saw = 1;
		terrain = cells[i].terrain_id;
	}
	return !saw || terrain == 0;
}

static int accept_gen(struct belief_cache *map, uint64_t world_gen)
{
	if (!map->known_gen) {
		map->world_gen = world_gen;
		map->known_gen = 1;
		return 1;
	}
	if (map->world_gen != 0 && world_gen == 0)
		return 0;
	if (world_gen != map->world_gen)
		clear_leaves(map, world_gen);
	return 1;
}

int belief_cache_merge(struct belief_cache *map, int32_t origin_x, int32_t origin_y,
		       uint64_t world_gen, const struct proto_map6_cell *cells, uint32_t ncells,
		       const struct proto_map_object *objs, uint32_t nobjs,
		       const char *const *names)
{
	struct touch_set touch;
	uint32_t i;
	int rc = 0;
	int ignored = 0;

	if (map == NULL || (ncells != 0 && cells == NULL))
		return -1;
	memset(&touch, 0, sizeof touch);
	pthread_mutex_lock(&map->mu);
	if (!map->ready) {
		ignored = 1;
		goto out;
	}
	if (!accept_gen(map, world_gen)) {
		ignored = 1;
		goto out;
	}
	for (i = 0; i < ncells; i++) {
		struct proto_map6_cell cell = cells[i];
		uint32_t index = 0;
		int wrote = 0;

		if (store_cell(map, &cell, &wrote, &index) != 0) {
			rc = -1;
			goto out;
		}
		if (wrote)
			note_touch(&touch, index);
	}
	for (i = 0; i < map->leaf_count; i++) {
		struct belief_leaf *leaf = map->slots[i];
		uint32_t o;

		if (leaf == NULL)
			continue;
		o = 0;
		while (o < leaf->object_count) {
			uint32_t p;
			int seen = 0;

			if (!in_window(leaf->objects[o].x, leaf->objects[o].y, origin_x, origin_y,
				       (int32_t)map->width) ||
			    terrain_kept(map, cells, ncells, leaf->objects[o].x,
					 leaf->objects[o].y)) {
				o++;
				continue;
			}
			for (p = 0; p < nobjs; p++) {
				if (objs != NULL && objs[p].object_id == leaf->objects[o].object_id) {
					seen = 1;
					break;
				}
			}
			if (seen) {
				o++;
				continue;
			}
			remove_object(map, leaf, o);
			note_touch(&touch, i);
		}
	}
	for (i = 0; i < nobjs; i++) {
		struct proto_map_object obj;
		uint16_t name_n = 0;
		uint32_t index = 0;
		uint32_t old_index = 0;
		int stored = 0;
		int moved = 0;

		if (objs == NULL)
			break;
		obj = objs[i];
		if (split_cell(map, obj.x, obj.y, &obj.x, &obj.y, NULL, NULL, NULL) != 0)
			continue;
		if (!in_window(obj.x, obj.y, origin_x, origin_y, (int32_t)map->width))
			continue;
		if (names != NULL && names[i] != NULL)
			name_n = (uint16_t)strlen(names[i]);
		if (place_object(map, &obj, names != NULL ? names[i] : NULL, name_n, &stored,
				 &index, &moved, &old_index) != 0) {
			rc = -1;
			goto out;
		}
		if (stored)
			note_touch(&touch, index);
		if (moved)
			note_touch(&touch, old_index);
	}
out:
	if (map->ready)
		finish_stamp(map, &touch);
	pthread_mutex_unlock(&map->mu);
	if (rc < 0)
		return -1;
	return ignored ? 1 : 0;
}

static int take_bytes(const uint8_t **p, const uint8_t *end, void *dst, size_t n)
{
	if ((size_t)(end - *p) < n)
		return -1;
	memcpy(dst, *p, n);
	*p += n;
	return 0;
}

static void drop_at(struct belief_cache *map, struct belief_leaf *leaf, int32_t x, int32_t y,
		    const uint64_t *kept, uint32_t nkept)
{
	uint32_t i = 0;

	if (leaf == NULL)
		return;
	while (i < leaf->object_count) {
		uint32_t k;
		int keep = 0;

		if (leaf->objects[i].x != x || leaf->objects[i].y != y) {
			i++;
			continue;
		}
		for (k = 0; k < nkept; k++) {
			if (kept[k] == leaf->objects[i].object_id) {
				keep = 1;
				break;
			}
		}
		if (keep) {
			i++;
			continue;
		}
		remove_object(map, leaf, i);
	}
}

static int set_pack_locked(struct belief_cache *map, uint64_t object_id, uint32_t count,
			   uint32_t cap, const uint64_t *item_id, const uint32_t *item_kind,
			   const int32_t *item_qty)
{
	struct belief_pack *slot = NULL;
	uint32_t i;

	if (object_id == 0 || count > PROTO_MAP6_CARGO_CAP)
		return 1;
	if (count > 0 && (item_id == NULL || item_kind == NULL || item_qty == NULL))
		return 1;
	for (i = 0; i < map->pack_n; i++) {
		if (map->packs[i].object_id == object_id) {
			slot = &map->packs[i];
			break;
		}
	}
	if (slot == NULL) {
		if (map->pack_n >= BELIEF_PACK_KEEP) {
			memmove(&map->packs[0], &map->packs[1],
				(BELIEF_PACK_KEEP - 1u) * sizeof map->packs[0]);
			map->pack_n = BELIEF_PACK_KEEP - 1u;
		}
		slot = &map->packs[map->pack_n++];
	}
	memset(slot, 0, sizeof *slot);
	slot->object_id = object_id;
	slot->count = count;
	slot->cap = cap;
	for (i = 0; i < count; i++) {
		slot->item_id[i] = item_id[i];
		slot->item_kind[i] = item_kind[i];
		slot->item_qty[i] = item_qty[i];
	}
	return 0;
}

static struct belief_pack *pack_of(struct belief_cache *map, uint64_t object_id)
{
	uint32_t i;

	for (i = 0; i < map->pack_n; i++) {
		if (map->packs[i].object_id == object_id)
			return &map->packs[i];
	}
	return NULL;
}

static void cargo_replace_locked(struct belief_cache *map, uint64_t *seen, uint32_t *nseen,
				 uint64_t account, uint64_t object, uint32_t kind, int32_t qty)
{
	struct belief_pack *slot;
	uint32_t i;
	int first = 1;

	if (account == 0)
		return;
	for (i = 0; i < *nseen; i++) {
		if (seen[i] == account) {
			first = 0;
			break;
		}
	}
	if (first) {
		if (*nseen >= BELIEF_PACK_KEEP)
			return;
		seen[(*nseen)++] = account;
		set_pack_locked(map, account, 0, PROTO_MAP6_CARGO_CAP, NULL, NULL, NULL);
	}
	if (object == 0)
		return;
	slot = pack_of(map, account);
	if (slot == NULL || slot->count >= PROTO_MAP6_CARGO_CAP)
		return;
	slot->item_id[slot->count] = object;
	slot->item_kind[slot->count] = kind;
	slot->item_qty[slot->count] = qty;
	slot->count++;
	if (slot->cap == 0)
		slot->cap = PROTO_MAP6_CARGO_CAP;
}

static int cargo_body(const uint8_t *body, uint32_t n, uint64_t *account, uint64_t *object,
		      uint32_t *kind, int32_t *qty)
{
	uint16_t name_len;
	uint16_t reserved;
	uint32_t pad;

	if (n < 28u)
		return -1;
	memcpy(account, body, sizeof *account);
	memcpy(object, body + 8, sizeof *object);
	memcpy(kind, body + 16, sizeof *kind);
	memcpy(qty, body + 20, sizeof *qty);
	memcpy(&name_len, body + 24, sizeof name_len);
	memcpy(&reserved, body + 26, sizeof reserved);
	if (reserved != 0 || name_len > PROTO_VIEW_NAME_MAX)
		return -1;
	pad = (4u - ((uint32_t)name_len % 4u)) % 4u;
	if (n != 28u + (uint32_t)name_len + pad)
		return -1;
	return 0;
}

int belief_cache_delta(struct belief_cache *map, const void *payload, uint32_t nbytes)
{
	const uint8_t *p;
	const uint8_t *end;
	struct proto_view_map_delta hdr;
	struct proto_view6_window win;
	struct touch_set touch;
	uint64_t *replaced = NULL;
	uint32_t nreplaced = 0;
	uint64_t cleared[BELIEF_PACK_KEEP];
	uint32_t ncleared = 0;
	uint32_t i;
	int rc = 0;

	if (map == NULL)
		return -1;
	memset(&touch, 0, sizeof touch);
	memset(cleared, 0, sizeof cleared);
	pthread_mutex_lock(&map->mu);
	if (!map->ready)
		goto out;
	if (payload == NULL) {
		rc = -1;
		goto out;
	}
	p = payload;
	end = p + nbytes;
	if (take_bytes(&p, end, &hdr, sizeof hdr) != 0 || hdr.reserved != 0 ||
	    hdr.ruleset_id != 6u || hdr.flags != 0) {
		rc = -1;
		goto out;
	}
	if (take_bytes(&p, end, &win, sizeof win) != 0 || win.reserved0 != 0 ||
	    win.reserved1 != 0 || win.world_gen != hdr.world_gen) {
		rc = -1;
		goto out;
	}
	if (!accept_gen(map, hdr.world_gen))
		goto out;
	if (hdr.op_count > 0) {
		replaced = calloc(hdr.op_count, sizeof *replaced);
		if (replaced == NULL) {
			rc = -1;
			goto out;
		}
	}
	for (i = 0; i < hdr.op_count; i++) {
		struct proto_delta_op op;
		const uint8_t *body;

		if (take_bytes(&p, end, &op, sizeof op) != 0 || op.reserved != 0 ||
		    (size_t)(end - p) < op.nbytes) {
			rc = -1;
			goto out;
		}
		body = p;
		p += op.nbytes;
		if (op.code == (uint16_t)PROTO_DELTA_CELL_REPLACE) {
			struct proto_map6_cell cell;
			uint32_t index = 0;
			int wrote = 0;

			if (op.nbytes != sizeof cell) {
				rc = -1;
				goto out;
			}
			memcpy(&cell, body, sizeof cell);
			if (store_cell(map, &cell, &wrote, &index) != 0) {
				rc = -1;
				goto out;
			}
			if (!wrote)
				continue;
			note_touch(&touch, index);
			drop_at(map, map->slots[index], cell.x, cell.y, replaced, nreplaced);
		} else if (op.code == (uint16_t)PROTO_DELTA_OBJECT_REPLACE) {
			struct proto_map_object obj;
			uint16_t name_n = 0;
			uint16_t reserved = 0;
			const uint8_t *text;
			uint32_t pad;
			uint32_t need;
			uint32_t index = 0;
			uint32_t old_index = 0;
			int stored = 0;
			int moved = 0;

			if (op.nbytes < sizeof obj + 4u) {
				rc = -1;
				goto out;
			}
			memcpy(&obj, body, sizeof obj);
			memcpy(&name_n, body + sizeof obj, sizeof name_n);
			memcpy(&reserved, body + sizeof obj + sizeof name_n, sizeof reserved);
			if (reserved != 0 || name_n > PROTO_VIEW_NAME_MAX) {
				rc = -1;
				goto out;
			}
			pad = (4u - ((uint32_t)name_n % 4u)) % 4u;
			need = (uint32_t)sizeof obj + 4u + name_n + pad;
			if (op.nbytes != need) {
				rc = -1;
				goto out;
			}
			text = body + sizeof obj + 4u;
			if (place_object(map, &obj, (const char *)text, name_n, &stored, &index,
					 &moved, &old_index) != 0) {
				rc = -1;
				goto out;
			}
			if (stored)
				note_touch(&touch, index);
			if (moved)
				note_touch(&touch, old_index);
			if (replaced != NULL && nreplaced < hdr.op_count)
				replaced[nreplaced++] = obj.object_id;
		} else if (op.code == (uint16_t)PROTO_DELTA_CARGO_REPLACE ||
			   op.code == (uint16_t)PROTO_DELTA_CARGO_ADD) {
			uint64_t account_id;
			uint64_t object_id;
			uint32_t kind;
			int32_t qty;

			if (cargo_body(body, op.nbytes, &account_id, &object_id, &kind, &qty) != 0) {
				rc = -1;
				goto out;
			}
			if (op.code == (uint16_t)PROTO_DELTA_CARGO_REPLACE)
				cargo_replace_locked(map, cleared, &ncleared, account_id, object_id,
						     kind, qty);
		} else if (op.code == (uint16_t)PROTO_DELTA_CARGO_REMOVE) {
			if (op.nbytes != 16u) {
				rc = -1;
				goto out;
			}
		} else {
			rc = -1;
			goto out;
		}
	}
	if (p != end)
		rc = -1;
out:
	if (map->ready)
		finish_stamp(map, &touch);
	pthread_mutex_unlock(&map->mu);
	free(replaced);
	return rc;
}

static void clamp_locked(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			 int32_t *view_x, int32_t *view_y)
{
	if (!map->ready || view_w == 0 || view_h == 0 || view_w > map->width ||
	    view_h > map->height) {
		*view_x = 0;
		*view_y = 0;
		return;
	}
	*view_x = wrap_axis(*view_x, (int32_t)map->width);
	*view_y = wrap_axis(*view_y, (int32_t)map->height);
}

void belief_cache_span(const struct belief_cache *map, uint32_t term_cols, uint32_t term_rows,
		       uint32_t *view_w, uint32_t *view_h)
{
	uint32_t w = 0;
	uint32_t h = 0;

	if (map != NULL) {
		pthread_mutex_lock((pthread_mutex_t *)&map->mu);
		if (map->ready && term_cols > 0 && term_rows > 0) {
			w = map->width < term_cols ? map->width : term_cols;
			h = map->height < term_rows ? map->height : term_rows;
		}
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	}
	if (view_w != NULL)
		*view_w = w;
	if (view_h != NULL)
		*view_h = h;
}

void belief_cache_clamp(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			int32_t *view_x, int32_t *view_y)
{
	if (view_x == NULL || view_y == NULL)
		return;
	if (map == NULL) {
		*view_x = 0;
		*view_y = 0;
		return;
	}
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	clamp_locked(map, view_w, view_h, view_x, view_y);
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
}

static void include_seen(int *any, int32_t *min_x, int32_t *min_y, int32_t *max_x, int32_t *max_y,
			 int32_t x, int32_t y)
{
	if (!*any) {
		*min_x = x;
		*max_x = x;
		*min_y = y;
		*max_y = y;
		*any = 1;
		return;
	}
	if (x < *min_x)
		*min_x = x;
	if (y < *min_y)
		*min_y = y;
	if (x > *max_x)
		*max_x = x;
	if (y > *max_y)
		*max_y = y;
}

static void seen_origin(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			int32_t *view_x, int32_t *view_y)
{
	int any = 0;
	int32_t min_x = 0;
	int32_t min_y = 0;
	int32_t max_x = 0;
	int32_t max_y = 0;
	int32_t span_x;
	int32_t span_y;
	uint32_t i;

	if (view_w == 0 || view_h == 0 || map->side == 0)
		return;
	for (i = 0; i < map->leaf_count; i++) {
		const struct belief_leaf *leaf = map->slots[i];
		uint32_t ox;
		uint32_t oy;
		uint32_t lx;
		uint32_t ly;
		uint32_t o;

		if (leaf == NULL)
			continue;
		ox = (i % map->leaves_wide) * map->side;
		oy = (i / map->leaves_wide) * map->side;
		for (ly = 0; ly < map->side; ly++) {
			for (lx = 0; lx < map->side; lx++) {
				const struct proto_map6_cell *cell =
					&leaf->cells[(size_t)ly * map->side + lx];

				if (cell->terrain_id == 0)
					continue;
				include_seen(&any, &min_x, &min_y, &max_x, &max_y,
					     (int32_t)(ox + lx), (int32_t)(oy + ly));
			}
		}
		for (o = 0; o < leaf->object_count; o++) {
			if (!on_map(map, leaf->objects[o].x, leaf->objects[o].y))
				continue;
			include_seen(&any, &min_x, &min_y, &max_x, &max_y, leaf->objects[o].x,
				     leaf->objects[o].y);
		}
	}
	if (!any)
		return;
	span_x = max_x - min_x + 1;
	span_y = max_y - min_y + 1;
	if (span_x >= (int32_t)view_w)
		*view_x = min_x + (span_x - (int32_t)view_w) / 2;
	else
		*view_x = min_x - ((int32_t)view_w - span_x) / 2;
	if (span_y >= (int32_t)view_h)
		*view_y = min_y + (span_y - (int32_t)view_h) / 2;
	else
		*view_y = min_y - ((int32_t)view_h - span_y) / 2;
}

void belief_cache_home(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
		       int have_player, int32_t player_x, int32_t player_y, int32_t *view_x,
		       int32_t *view_y)
{
	int32_t x = 0;
	int32_t y = 0;

	if (view_x == NULL || view_y == NULL)
		return;
	if (map == NULL) {
		*view_x = 0;
		*view_y = 0;
		return;
	}
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (have_player && view_w > 0 && view_h > 0) {
		uint32_t col = view_w / 2u;
		uint32_t row = view_h / 2u;

		x = player_x - (int32_t)col;
		y = player_y - (int32_t)((view_h - 1u) - row);
	} else {
		seen_origin(map, view_w, view_h, &x, &y);
	}
	clamp_locked(map, view_w, view_h, &x, &y);
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	*view_x = x;
	*view_y = y;
}

int belief_cache_nudge(const struct belief_cache *map, uint32_t view_w, uint32_t view_h, int dx,
		       int dy, int32_t *view_x, int32_t *view_y)
{
	int32_t x;
	int32_t y;
	int moved;

	if (map == NULL || view_x == NULL || view_y == NULL)
		return 0;
	x = *view_x + dx;
	y = *view_y + dy;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	clamp_locked(map, view_w, view_h, &x, &y);
	moved = x != *view_x || y != *view_y;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	*view_x = x;
	*view_y = y;
	return moved;
}

char belief_player_glyph(uint64_t object_id)
{
	uint64_t account;

	if (object_id < PROTO_PLAYER_OBJECT_BASE)
		return 'P';
	account = object_id - PROTO_PLAYER_OBJECT_BASE;
	if (account >= 1u && account <= 9u)
		return (char)('0' + (int)account);
	return 'P';
}

static char terrain_glyph(uint32_t terrain)
{
	if (terrain == 0)
		return ' ';
	if (terrain == PROTO_TERRAIN_WATER)
		return '~';
	if (terrain == PROTO_TERRAIN_COAST)
		return '.';
	if (terrain == PROTO_TERRAIN_PLAINS)
		return ',';
	if (terrain == PROTO_TERRAIN_FOREST)
		return ';';
	if (terrain == PROTO_TERRAIN_MOUNTAIN)
		return '^';
	return '?';
}

static int glyph_class(uint32_t kind)
{
	if (kind == 30u)
		return 0;
	if (kind == 40u || kind == 50u || kind == 60u || kind == 70u || kind == 80u || kind == 90u)
		return 1;
	if (kind == 31u || kind == 41u || kind == 51u || kind == 61u || kind == 71u ||
	    kind == 81u || kind == 91u)
		return 2;
	if (kind == 22u)
		return 3;
	if (kind == 20u)
		return 4;
	if (kind == 11u)
		return 5;
	return 6;
}

static char kind_glyph(uint32_t kind, uint64_t object_id)
{
	if (kind == 30u)
		return belief_player_glyph(object_id);
	if (kind == 31u)
		return 'p';
	if (kind == 40u)
		return 'H';
	if (kind == 41u)
		return 'h';
	if (kind == 50u)
		return 'D';
	if (kind == 51u)
		return 'd';
	if (kind == 60u)
		return 'R';
	if (kind == 61u)
		return 'r';
	if (kind == 70u)
		return 'S';
	if (kind == 71u)
		return 's';
	if (kind == 80u)
		return 'L';
	if (kind == 81u)
		return 'l';
	if (kind == 90u)
		return 'B';
	if (kind == 91u)
		return 'b';
	if (kind == 22u)
		return '@';
	if (kind == 20u)
		return '#';
	if (kind == 11u)
		return '{';
	return '?';
}

static char object_glyph(const struct belief_cache *map, int32_t x, int32_t y)
{
	int32_t wx;
	int32_t wy;
	uint32_t index;
	struct belief_leaf *leaf;
	int have = 0;
	int best_class = 7;
	uint32_t best_kind = 0;
	char best = 0;
	uint32_t i;

	if (split_cell(map, x, y, &wx, &wy, &index, NULL, NULL) != 0)
		return 0;
	leaf = map->slots[index];
	if (leaf == NULL)
		return 0;
	for (i = 0; i < leaf->object_count; i++) {
		const struct proto_map_object *obj = &leaf->objects[i];
		int class;

		if (obj->x != wx || obj->y != wy)
			continue;
		class = glyph_class(obj->designation_id);
		if (have && class > best_class)
			continue;
		if (have && class == best_class &&
		    ((class != 1 && class != 2) || obj->designation_id >= best_kind))
			continue;
		have = 1;
		best_class = class;
		best_kind = obj->designation_id;
		best = kind_glyph(obj->designation_id, obj->object_id);
	}
	if (!have)
		return 0;
	return best;
}

int belief_cache_paint(const struct belief_cache *map, int32_t view_x, int32_t view_y,
		       uint32_t view_w, uint32_t view_h, int have_live, int32_t live_x,
		       int32_t live_y, int have_player, int32_t player_x, int32_t player_y,
		       char player_glyph, char *chars, uint8_t *dim)
{
	uint32_t row;
	uint32_t col;

	if (map == NULL || chars == NULL || dim == NULL || view_w == 0 || view_h == 0)
		return -1;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return -1;
	}
	for (row = 0; row < view_h; row++) {
		int32_t y = view_y + (int32_t)view_h - 1 - (int32_t)row;

		for (col = 0; col < view_w; col++) {
			int32_t x = view_x + (int32_t)col;
			int32_t sx = wrap_axis(x, (int32_t)map->width);
			int32_t sy = wrap_axis(y, (int32_t)map->height);
			size_t at = (size_t)row * view_w + col;
			struct proto_map6_cell *slot;
			char glyph = ' ';
			char obj;
			int live = 0;

			obj = object_glyph(map, sx, sy);
			if (obj != 0)
				glyph = obj;
			else {
				slot = cell_ptr((struct belief_cache *)map, sx, sy);
				if (slot != NULL)
					glyph = terrain_glyph(slot->terrain_id);
			}
			if (have_player && player_glyph != 0 &&
			    wrap_axis(x, (int32_t)map->width) ==
				    wrap_axis(player_x, (int32_t)map->width) &&
			    wrap_axis(y, (int32_t)map->height) ==
				    wrap_axis(player_y, (int32_t)map->height))
				glyph = player_glyph;
			if (have_live && in_window(x, y, live_x, live_y, (int32_t)map->width))
				live = 1;
			chars[at] = glyph;
			dim[at] = (uint8_t)(live ? 0 : 1);
		}
	}
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return 0;
}

int belief_walkable(uint32_t terrain)
{
	return terrain == PROTO_TERRAIN_COAST || terrain == PROTO_TERRAIN_PLAINS ||
	       terrain == PROTO_TERRAIN_FOREST;
}

int32_t belief_wrap(int32_t v, uint16_t side, uint16_t wide)
{
	int32_t world;

	if (side == 0 || wide == 0)
		return v;
	world = (int32_t)side * (int32_t)wide;
	return wrap_axis(v, world);
}

int belief_leaf_index(int32_t x, int32_t y, uint16_t side, uint16_t wide, uint32_t *index)
{
	int32_t world;
	int32_t sx;
	int32_t sy;
	int32_t gx;
	int32_t gy;

	if (index == NULL || side == 0 || wide == 0)
		return -1;
	world = (int32_t)side * (int32_t)wide;
	sx = wrap_axis(x, world);
	sy = wrap_axis(y, world);
	gx = sx / (int32_t)side;
	gy = sy / (int32_t)side;
	*index = (uint32_t)gy * wide + (uint32_t)gx;
	return 0;
}

static int32_t axis_gap(int32_t a, int32_t b, int32_t world)
{
	int32_t d;

	if (world <= 0)
		return 0;
	a = wrap_axis(a, world);
	b = wrap_axis(b, world);
	d = a - b;
	if (d < 0)
		d = -d;
	if (world - d < d)
		d = world - d;
	return d;
}

/* Short signed arc. A half-width arc stays positive. */
static int32_t signed_delta(int32_t from, int32_t to, int32_t world)
{
	int32_t d;

	if (world <= 0)
		return to - from;
	from = wrap_axis(from, world);
	to = wrap_axis(to, world);
	d = to - from;
	if (d > world / 2)
		d -= world;
	if (d < -(world / 2))
		d += world;
	return d;
}

/* Indices match north, west, south, east. Heading is the longer axis.
 * Right of east is south, of west is north, of north is east, of south
 * is west. A tied candidate yields to the right-hand cardinal, then the
 * left, then the earlier scan.
 */
static int keep_right_replaces(int cand, int best, int32_t line_x, int32_t line_y)
{
	int32_t ax = line_x < 0 ? -line_x : line_x;
	int32_t ay = line_y < 0 ? -line_y : line_y;
	int right;
	int left;

	if (best < 0)
		return 1;
	if (ax == 0 && ay == 0)
		return 0;
	if (ax >= ay) {
		if (line_x >= 0) {
			right = 2;
			left = 0;
		} else {
			right = 0;
			left = 2;
		}
	} else if (line_y >= 0) {
		right = 3;
		left = 1;
	} else {
		right = 1;
		left = 3;
	}
	if (cand == right)
		return 1;
	if (best == right)
		return 0;
	if (cand == left)
		return 1;
	return 0;
}

#define BELIEF_STEP_BUDGET 4096u
#define BELIEF_STEP_SLOTS 8192u

struct step_visit {
	int32_t x;
	int32_t y;
	int32_t path;
	uint8_t first;
	uint8_t used;
};

struct step_node {
	int32_t x;
	int32_t y;
	int32_t path;
	uint8_t first;
};

_Static_assert((BELIEF_STEP_SLOTS & (BELIEF_STEP_SLOTS - 1u)) == 0u, "step slots");

static uint32_t step_hash(int32_t x, int32_t y)
{
	uint32_t h = (uint32_t)x * 0x9e3779b1u;

	h ^= (uint32_t)y * 0x85ebca6bu;
	return h & (BELIEF_STEP_SLOTS - 1u);
}

/* Index of this cell, or of an empty slot. -1 when the table is full. */
static int visit_slot(struct step_visit *tab, int32_t x, int32_t y, int *found)
{
	uint32_t i = step_hash(x, y);
	uint32_t n;

	*found = 0;
	for (n = 0; n < BELIEF_STEP_SLOTS; n++) {
		if (!tab[i].used)
			return (int)i;
		if (tab[i].x == x && tab[i].y == y) {
			*found = 1;
			return (int)i;
		}
		i = (i + 1u) & (BELIEF_STEP_SLOTS - 1u);
	}
	return -1;
}

/* 1 when this cell cannot be entered. The body cell stays open.
 * A missing leaf and terrain 0 stay open. Water and mountain close.
 * A non-carried object closes its cell, except goal_id and self_id.
 */
static int cell_blocks(struct belief_cache *map, int32_t x, int32_t y, int32_t from_x,
		       int32_t from_y, uint64_t goal_id, uint64_t self_id)
{
	int32_t wx;
	int32_t wy;
	uint32_t index;
	uint32_t lx;
	uint32_t ly;
	struct belief_leaf *leaf;
	struct proto_map6_cell *slot;
	uint32_t terrain;
	uint32_t o;

	if (split_cell(map, x, y, &wx, &wy, &index, &lx, &ly) != 0)
		return 1;
	if (wx == from_x && wy == from_y)
		return 0;
	leaf = map->slots[index];
	if (leaf == NULL)
		return 0;
	slot = &leaf->cells[(size_t)ly * map->side + lx];
	terrain = slot->terrain_id;
	if (terrain == PROTO_TERRAIN_WATER || terrain == PROTO_TERRAIN_MOUNTAIN)
		return 1;
	if (terrain != 0 && !belief_walkable(terrain))
		return 1;
	for (o = 0; o < leaf->object_count && o < PROTO_MAP6_OBJECT_CAP; o++) {
		const struct proto_map_object *obj = &leaf->objects[o];

		if (obj->x != wx || obj->y != wy)
			continue;
		if ((obj->flags & PROTO_OBJECT_CARRIED) != 0)
			continue;
		if (goal_id != 0 && obj->object_id == goal_id)
			continue;
		if (self_id != 0 && obj->object_id == self_id)
			continue;
		return 1;
	}
	return 0;
}

static int alloc_step_bufs(struct belief_cache *map)
{
	free_step_bufs(map);
	map->step_tab = calloc(BELIEF_STEP_SLOTS, sizeof *map->step_tab);
	map->step_q = malloc(sizeof *map->step_q * BELIEF_STEP_BUDGET);
	if (map->step_tab == NULL || map->step_q == NULL) {
		free_step_bufs(map);
		return -1;
	}
	return 0;
}

int belief_cache_first_step(struct belief_cache *map, int32_t from_x, int32_t from_y, int32_t to_x,
			    int32_t to_y, uint64_t goal_id, uint64_t self_id, uint16_t skip,
			    uint16_t *cardinal)
{
	static const int dxs[4] = {0, -1, 0, 1};
	static const int dys[4] = {1, 0, -1, 0};
	static const uint16_t acts[4] = {PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S,
					 PROTO_ACTION_D};
	struct step_visit *tab;
	struct step_node *q;
	int32_t width;
	int32_t height;
	int32_t line_x;
	int32_t line_y;
	int32_t best_path = 0;
	int32_t best_dist = 0;
	int32_t start_dist;
	int best_dir = -1;
	int have = 0;
	int approach = 0;
	int32_t approach_dist = 0;
	int32_t approach_path = 0;
	int approach_dir = -1;
	int expand = 1;
	uint32_t nvisit = 0;
	uint32_t qh = 0;
	uint32_t qn = 0;
	int found = 0;
	int at;

	if (map == NULL || cardinal == NULL)
		return 1;
	pthread_mutex_lock(&map->mu);
	if (!map->ready || map->slots == NULL || map->width == 0 || map->height == 0 ||
	    map->side == 0 || map->step_tab == NULL || map->step_q == NULL) {
		pthread_mutex_unlock(&map->mu);
		return 1;
	}
	memset(map->step_tab, 0, sizeof *map->step_tab * BELIEF_STEP_SLOTS);
	tab = map->step_tab;
	q = map->step_q;
	width = (int32_t)map->width;
	height = (int32_t)map->height;
	from_x = wrap_axis(from_x, width);
	from_y = wrap_axis(from_y, height);
	to_x = wrap_axis(to_x, width);
	to_y = wrap_axis(to_y, height);
	line_x = signed_delta(from_x, to_x, width);
	line_y = signed_delta(from_y, to_y, height);
	{
		int32_t sdx = axis_gap(from_x, to_x, width);
		int32_t sdy = axis_gap(from_y, to_y, height);

		start_dist = sdx > sdy ? sdx : sdy;
	}
	at = visit_slot(tab, from_x, from_y, &found);
	if (at < 0) {
		pthread_mutex_unlock(&map->mu);
		return 1;
	}
	tab[at].used = 1;
	tab[at].x = from_x;
	tab[at].y = from_y;
	tab[at].path = 0;
	tab[at].first = 0;
	nvisit = 1;
	q[0].x = from_x;
	q[0].y = from_y;
	q[0].path = 0;
	q[0].first = 0;
	qn = 1;
	while (qn > 0) {
		struct step_node node = q[qh];
		int dir;

		qh = (qh + 1u) % BELIEF_STEP_BUDGET;
		qn--;
		if (have && node.path > best_path)
			break;
		if (node.path > 0) {
			int32_t dx = axis_gap(node.x, to_x, width);
			int32_t dy = axis_gap(node.y, to_y, height);
			int32_t dist = dx > dy ? dx : dy;

			if (dist == 1 &&
			    (!have || node.path < best_path ||
			     (node.path == best_path && dist < best_dist) ||
			     (node.path == best_path && dist == best_dist &&
			      keep_right_replaces((int)node.first, best_dir, line_x, line_y)))) {
				have = 1;
				best_path = node.path;
				best_dist = dist;
				best_dir = (int)node.first;
			}
			if (!have &&
			    (!approach || dist < approach_dist ||
			     (dist == approach_dist && node.path < approach_path) ||
			     (dist == approach_dist && node.path == approach_path &&
			      keep_right_replaces((int)node.first, approach_dir, line_x,
						  line_y)))) {
				approach = 1;
				approach_dist = dist;
				approach_path = node.path;
				approach_dir = (int)node.first;
			}
		}
		if (have || !expand)
			continue;
		for (dir = 0; dir < 4; dir++) {
			int32_t nx;
			int32_t ny;
			uint8_t first;
			uint32_t tail;

			if (node.path == 0 && skip != 0 && acts[dir] == skip)
				continue;
			nx = wrap_axis(node.x + dxs[dir], width);
			ny = wrap_axis(node.y + dys[dir], height);
			first = node.path == 0 ? (uint8_t)dir : node.first;

			found = 0;
			at = visit_slot(tab, nx, ny, &found);
			if (at < 0 || found)
				continue;
			if (cell_blocks(map, nx, ny, from_x, from_y, goal_id, self_id))
				continue;
			if (nvisit >= BELIEF_STEP_BUDGET) {
				expand = 0;
				break;
			}
			tab[at].used = 1;
			tab[at].x = nx;
			tab[at].y = ny;
			tab[at].path = node.path + 1;
			tab[at].first = first;
			nvisit++;
			if (qn >= BELIEF_STEP_BUDGET) {
				expand = 0;
				break;
			}
			tail = (qh + qn) % BELIEF_STEP_BUDGET;
			q[tail].x = nx;
			q[tail].y = ny;
			q[tail].path = node.path + 1;
			q[tail].first = first;
			qn++;
		}
	}
	if (!have && approach && approach_dist <= start_dist && approach_dir >= 0 &&
	    approach_dir <= 3) {
		have = 1;
		best_dir = approach_dir;
	}
	pthread_mutex_unlock(&map->mu);
	if (!have || best_dir < 0 || best_dir > 3)
		return 1;
	*cardinal = acts[best_dir];
	return 0;
}

int belief_cache_nearest(struct belief_cache *map, uint32_t designation, int32_t from_x,
			 int32_t from_y, uint32_t required, uint64_t *object_id, int32_t *x,
			 int32_t *y)
{
	uint32_t i;
	int have = 0;
	uint64_t best_id = 0;
	int32_t best_x = 0;
	int32_t best_y = 0;
	int32_t best_d = 0;
	int32_t world = 0;

	if (map == NULL || object_id == NULL || x == NULL || y == NULL)
		return 1;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return 1;
	}
	world = (int32_t)map->width;
	for (i = 0; i < map->leaf_count; i++) {
		struct belief_leaf *leaf = map->slots[i];
		uint32_t o;

		if (leaf == NULL)
			continue;
		for (o = 0; o < leaf->object_count; o++) {
			const struct proto_map_object *obj = &leaf->objects[o];
			int32_t dx;
			int32_t dy;
			int32_t dist;

			if (designation != 0 && obj->designation_id != designation)
				continue;
			if (required != 0 && (obj->flags & required) != required)
				continue;
			dx = axis_gap(obj->x, from_x, world);
			dy = axis_gap(obj->y, from_y, world);
			dist = dx > dy ? dx : dy;
			if (!have || dist < best_d || (dist == best_d && obj->object_id < best_id)) {
				have = 1;
				best_d = dist;
				best_id = obj->object_id;
				best_x = obj->x;
				best_y = obj->y;
			}
		}
	}
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	if (!have)
		return 1;
	*object_id = best_id;
	*x = best_x;
	*y = best_y;
	return 0;
}

int belief_cache_terrain(struct belief_cache *map, int32_t x, int32_t y, uint32_t *terrain)
{
	struct proto_map6_cell *slot;

	if (map == NULL || terrain == NULL)
		return 1;
	pthread_mutex_lock(&map->mu);
	slot = NULL;
	if (map->ready)
		slot = cell_ptr(map, x, y);
	if (slot == NULL || slot->terrain_id == 0) {
		pthread_mutex_unlock(&map->mu);
		return 1;
	}
	*terrain = slot->terrain_id;
	pthread_mutex_unlock(&map->mu);
	return 0;
}

int belief_cache_locate(struct belief_cache *map, uint64_t object_id, int32_t *x, int32_t *y)
{
	uint32_t leaf_index;
	uint32_t slot;

	if (map == NULL || x == NULL || y == NULL)
		return 1;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (!map->ready || !locate_object(map, object_id, &leaf_index, &slot)) {
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return 1;
	}
	*x = wrap_axis(map->slots[leaf_index]->objects[slot].x, (int32_t)map->width);
	*y = wrap_axis(map->slots[leaf_index]->objects[slot].y, (int32_t)map->height);
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return 0;
}

int belief_cache_forget(struct belief_cache *map, uint64_t object_id)
{
	uint32_t leaf_index;
	uint32_t slot;

	if (map == NULL)
		return 0;
	pthread_mutex_lock(&map->mu);
	if (map->ready && locate_object(map, object_id, &leaf_index, &slot)) {
		remove_object(map, map->slots[leaf_index], slot);
		release_if_blank(map, leaf_index);
	}
	pthread_mutex_unlock(&map->mu);
	return 0;
}

int belief_cache_set_pack(struct belief_cache *map, uint64_t object_id, uint32_t count,
			  uint32_t cap, const uint64_t *item_id, const uint32_t *item_kind,
			  const int32_t *item_qty)
{
	int rc;

	if (map == NULL)
		return 1;
	pthread_mutex_lock(&map->mu);
	rc = set_pack_locked(map, object_id, count, cap, item_id, item_kind, item_qty);
	pthread_mutex_unlock(&map->mu);
	return rc;
}

int belief_cache_find_open(struct belief_cache *map, uint32_t designation, int32_t from_x,
			   int32_t from_y, uint64_t *object_id, int32_t *x, int32_t *y)
{
	uint32_t i;
	int have = 0;
	uint64_t best_id = 0;
	int32_t best_x = 0;
	int32_t best_y = 0;
	int32_t best_d = 0;
	int32_t world = 0;

	if (map == NULL || object_id == NULL || x == NULL || y == NULL)
		return 1;
	pthread_mutex_lock(&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock(&map->mu);
		return 1;
	}
	world = (int32_t)map->width;
	for (i = 0; i < map->leaf_count; i++) {
		struct belief_leaf *leaf = map->slots[i];
		uint32_t o;

		if (leaf == NULL)
			continue;
		for (o = 0; o < leaf->object_count; o++) {
			const struct proto_map_object *obj = &leaf->objects[o];
			const struct belief_pack *pack;
			int32_t dx;
			int32_t dy;
			int32_t dist;

			if (designation != 0 && obj->designation_id != designation)
				continue;
			pack = pack_of(map, obj->object_id);
			if (pack == NULL || pack->cap == 0 || pack->count >= pack->cap)
				continue;
			dx = axis_gap(obj->x, from_x, world);
			dy = axis_gap(obj->y, from_y, world);
			dist = dx > dy ? dx : dy;
			if (!have || dist < best_d || (dist == best_d && obj->object_id < best_id)) {
				have = 1;
				best_d = dist;
				best_id = obj->object_id;
				best_x = obj->x;
				best_y = obj->y;
			}
		}
	}
	pthread_mutex_unlock(&map->mu);
	if (!have)
		return 1;
	*object_id = best_id;
	*x = best_x;
	*y = best_y;
	return 0;
}
