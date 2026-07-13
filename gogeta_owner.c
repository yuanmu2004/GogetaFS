/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Runtime logical-owner tracking for Gogeta deduplicated blocks.
 */

#include <linux/slab.h>

#include "f2fs.h"

bool gogeta_owner_key_equal(const struct gogeta_owner_key *a,
			    const struct gogeta_owner_key *b)
{
	return a->ino == b->ino && a->nid == b->nid &&
		a->nofs == b->nofs && a->ofs_in_node == b->ofs_in_node;
}

void gogeta_owner_entry_init(struct gogeta_rht_entry *entry)
{
	spin_lock_init(&entry->owner_lock);
	INIT_HLIST_HEAD(&entry->extra_owners);
	entry->owner_count = 0;
	entry->first_owner_valid = false;
	entry->relocating = false;
}

void gogeta_owner_entry_destroy(struct gogeta_meta *meta,
				struct gogeta_rht_entry *entry)
{
	struct gogeta_owner *owner;
	struct hlist_node *tmp;

	hlist_for_each_entry_safe(owner, tmp, &entry->extra_owners, node) {
		hlist_del(&owner->node);
		kmem_cache_free(meta->owner_cache, owner);
	}
	entry->owner_count = 0;
	entry->first_owner_valid = false;
}

static bool gogeta_owner_exists_locked(struct gogeta_rht_entry *entry,
				       const struct gogeta_owner_key *key)
{
	struct gogeta_owner *owner;

	if (entry->first_owner_valid &&
		gogeta_owner_key_equal(&entry->first_owner.key, key))
		return true;

	hlist_for_each_entry(owner, &entry->extra_owners, node) {
		if (gogeta_owner_key_equal(&owner->key, key))
			return true;
	}
	return false;
}

int gogeta_owner_add(struct gogeta_meta *meta,
		     struct gogeta_rht_entry *entry,
		     const struct gogeta_owner_key *key, gfp_t gfp)
{
	struct gogeta_owner *owner;

	spin_lock(&entry->owner_lock);
	if (gogeta_owner_exists_locked(entry, key)) {
		spin_unlock(&entry->owner_lock);
		return -EEXIST;
	}
	if (!entry->first_owner_valid) {
		entry->first_owner.key = *key;
		entry->first_owner_valid = true;
		entry->owner_count = 1;
		spin_unlock(&entry->owner_lock);
		return 0;
	}
	spin_unlock(&entry->owner_lock);

	owner = kmem_cache_alloc(meta->owner_cache, gfp);
	if (!owner)
		return -ENOMEM;
	owner->key = *key;

	spin_lock(&entry->owner_lock);
	if (gogeta_owner_exists_locked(entry, key)) {
		spin_unlock(&entry->owner_lock);
		kmem_cache_free(meta->owner_cache, owner);
		return -EEXIST;
	}
	if (!entry->first_owner_valid) {
		entry->first_owner.key = *key;
		entry->first_owner_valid = true;
		entry->owner_count = 1;
		spin_unlock(&entry->owner_lock);
		kmem_cache_free(meta->owner_cache, owner);
		return 0;
	}
	hlist_add_head(&owner->node, &entry->extra_owners);
	entry->owner_count++;
	spin_unlock(&entry->owner_lock);
	return 0;
}

int gogeta_owner_remove(struct gogeta_meta *meta,
			struct gogeta_rht_entry *entry,
			const struct gogeta_owner_key *key)
{
	struct gogeta_owner *owner;
	struct gogeta_owner *removed = NULL;
	struct hlist_node *tmp;

	spin_lock(&entry->owner_lock);
	if (entry->first_owner_valid &&
		gogeta_owner_key_equal(&entry->first_owner.key, key)) {
		if (hlist_empty(&entry->extra_owners)) {
			entry->first_owner_valid = false;
			entry->owner_count = 0;
		} else {
			removed = hlist_entry(entry->extra_owners.first,
					      struct gogeta_owner, node);
			entry->first_owner.key = removed->key;
			hlist_del(&removed->node);
			entry->owner_count--;
		}
		spin_unlock(&entry->owner_lock);
		if (removed)
			kmem_cache_free(meta->owner_cache, removed);
		return 0;
	}

	hlist_for_each_entry_safe(owner, tmp, &entry->extra_owners, node) {
		if (!gogeta_owner_key_equal(&owner->key, key))
			continue;
		hlist_del(&owner->node);
		entry->owner_count--;
		removed = owner;
		break;
	}
	spin_unlock(&entry->owner_lock);

	if (!removed)
		return -ENOENT;
	kmem_cache_free(meta->owner_cache, removed);
	return 0;
}

int gogeta_owner_snapshot(struct gogeta_rht_entry *entry,
			  struct gogeta_owner_key **owners,
			  unsigned int *owner_count)
{
	struct gogeta_owner_key *snapshot;
	struct gogeta_owner *owner;
	unsigned int expected;
	unsigned int copied = 0;

	spin_lock(&entry->owner_lock);
	expected = entry->owner_count;
	spin_unlock(&entry->owner_lock);

	if (!expected) {
		*owners = NULL;
		*owner_count = 0;
		return 0;
	}

	snapshot = kvmalloc_array(expected, sizeof(*snapshot), GFP_NOFS);
	if (!snapshot)
		return -ENOMEM;

	spin_lock(&entry->owner_lock);
	if (entry->owner_count != expected || !entry->first_owner_valid) {
		spin_unlock(&entry->owner_lock);
		kvfree(snapshot);
		return -EUCLEAN;
	}
	snapshot[copied++] = entry->first_owner.key;
	hlist_for_each_entry(owner, &entry->extra_owners, node) {
		if (copied >= expected)
			break;
		snapshot[copied++] = owner->key;
	}
	spin_unlock(&entry->owner_lock);

	if (copied != expected) {
		kvfree(snapshot);
		return -EUCLEAN;
	}

	*owners = snapshot;
	*owner_count = expected;
	return 0;
}

void gogeta_owner_snapshot_free(struct gogeta_owner_key *owners)
{
	kvfree(owners);
}
