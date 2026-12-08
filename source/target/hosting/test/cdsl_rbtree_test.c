/*
 * cdsl_rbtree_test.c
 *
 *  Created on: Mar 26, 2016
 *      Author: innocentevil
 */

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#include "cdsl_hash.h"
#include "cdsl_rbtree.h"
#include "cdsl_rbtree_test.h"
#include "file_serializer.h"
#include "serializer_test.h"

static rbtreeNode_t node_pool[TEST_SIZE];
static rbtreeNode_t replace;
static int keys[TEST_SIZE];

struct compete_req {
	rbtreeRoot_t* root;
	trkey_t base;
	pthread_mutex_t* lock;
};


typedef struct person {
	rbtreeNode_t node;
	char         name[20];
}person_t;

static person_t people[SER_SIZE];


static BOOL is_match(base_treeNode_t* node, trkey_t key);


static DECLARE_SERIALIZER_ON_ERROR(onSerError);
static DECLARE_SERIALIZER_ON_NODE(onSerNode);
static DECLARE_SERIALIZER_ON_COMPLETE(onSerDone);


static cdsl_serializerUsrCallback_t callback = {
		.on_complete = onSerDone,
		.on_node_to_data = onSerNode,
		.on_error = onSerError
};



/*
 * Red-black delete-path regression test (deterministic).
 *
 * After every insert/delete operation the whole tree is verified for:
 *   - BST ordering (strictly increasing in-order keys)
 *   - node set / count against the expected membership bitmap
 *   - root is black
 *   - no red-red adjacency
 *   - uniform black-height (every internal node compares the black
 *     contributions of its two child slots; a NIL slot counts as one
 *     black, mirroring the tagged-pointer convention of cdsl_rbtree.c
 *     where bit 0 of a child pointer is RED)
 *   - logarithmic depth bound: node depth (root = 1) <= 2*ceil(log2(n+1))+1
 *
 * All workloads use fixed data and a fixed-seed xorshift, never rand(),
 * so a failure is always reproducible.
 */
#define INV_MAX_KEY 128

static rbtreeNode_t inv_pool[INV_MAX_KEY];
static unsigned char inv_present[INV_MAX_KEY];
static int inv_live;
static trkey_t inv_order[INV_MAX_KEY + 8];
static int inv_order_n;
static trkey_t inv_expect[INV_MAX_KEY];
static int inv_expect_n;
static trkey_t inv_prev_key;
static int inv_have_prev;
static int inv_max_depth;
static int inv_bst_viol, inv_set_viol, inv_count_viol, inv_bh_viol;
static int inv_rr_viol, inv_rootred, inv_depth_viol;

static unsigned int inv_rng = 2463534242u;

static unsigned int inv_rnd(void)
{
	inv_rng ^= inv_rng << 13;
	inv_rng ^= inv_rng >> 17;
	inv_rng ^= inv_rng << 5;
	return inv_rng;
}

/* f(node_c) = #black nodes on the path node_c -> NIL, both inclusive.
 * Returns 1 for a NIL slot (it counts as one black). */
static int inv_f(rbtreeNode_t *node_c, int depth)
{
	if (!((__cdsl_uaddr_t)node_c & ~(__cdsl_uaddr_t)1))
		return 1;
	if (depth > 40)
	{
		/* corrupted tree: runaway depth or a cycle */
		inv_depth_viol++;
		return 1;
	}
	{
		rbtreeNode_t *n = (rbtreeNode_t *)((__cdsl_uaddr_t)node_c & ~(__cdsl_uaddr_t)1);
		int fl = inv_f(n->left, depth + 1);
		/* in-order: visit self between the left and right subtree */
		if (inv_order_n < INV_MAX_KEY + 8)
			inv_order[inv_order_n] = n->key;
		inv_order_n++;
		if (inv_have_prev && !(inv_prev_key < n->key))
			inv_bst_viol++;
		inv_prev_key = n->key;
		inv_have_prev = 1;
		int fr = inv_f(n->right, depth + 1);
		if (fl != fr)
			inv_bh_viol++;
		if (((__cdsl_uaddr_t)node_c & 1) &&
			((((__cdsl_uaddr_t)n->left) & 1) || (((__cdsl_uaddr_t)n->right) & 1)))
			inv_rr_viol++;
		if (depth > inv_max_depth)
			inv_max_depth = depth;
		return fl + (((__cdsl_uaddr_t)node_c & 1) ? 0 : 1);
	}
}

static int inv_check(rbtreeRoot_t *root)
{
	int i, total, bound, b;
	inv_order_n = 0;
	inv_have_prev = 0;
	inv_prev_key = 0;
	inv_max_depth = 0;
	inv_bst_viol = inv_set_viol = inv_count_viol = inv_bh_viol = 0;
	inv_rr_viol = inv_rootred = inv_depth_viol = 0;

	inv_expect_n = 0;
	for (i = 0; i < INV_MAX_KEY; i++)
		if (inv_present[i])
			inv_expect[inv_expect_n++] = (trkey_t)i;

	if (root->entry)
		inv_f(root->entry, 1);

	if (inv_live && ((__cdsl_uaddr_t)root->entry & 1))
		inv_rootred++;

	if (inv_order_n != inv_live)
		inv_count_viol++;
	else
	{
		for (i = 0; i < inv_order_n; i++)
			if (inv_order[i] != inv_expect[i])
			{
				inv_set_viol++;
				break;
			}
	}

	if (inv_live > 0)
	{
		b = 1;
		while (((1 << b) - 1) < inv_live + 1)
			b++;
		bound = 2 * b + 1;
		if (inv_max_depth > bound)
			inv_depth_viol++;
	}

	total = inv_bst_viol + inv_set_viol + inv_count_viol + inv_bh_viol +
			inv_rr_viol + inv_rootred + inv_depth_viol;
	if (total)
	{
		PRINT_ERR("rbtree invariant violation: bst=%d set=%d count=%d bh=%d rr=%d rootred=%d depth=%d (n=%d maxdepth=%d)\n",
				  inv_bst_viol, inv_set_viol, inv_count_viol, inv_bh_viol,
				  inv_rr_viol, inv_rootred, inv_depth_viol, inv_live, inv_max_depth);
	}
	return total;
}

static void inv_reset(rbtreeRoot_t *root)
{
	cdsl_rbtreeRootInit(root);
	memset(inv_present, 0, sizeof(inv_present));
	inv_live = 0;
	inv_rng = 2463534242u;
}

static void inv_insert(rbtreeRoot_t *root, int key)
{
	cdsl_rbtreeNodeInit(&inv_pool[key], (trkey_t)key);
	cdsl_rbtreeInsert(root, &inv_pool[key], FALSE);
	inv_present[key] = 1;
	inv_live++;
}

static int inv_delete(rbtreeRoot_t *root, int key)
{
	rbtreeNode_t *del = cdsl_rbtreeDelete(root, (trkey_t)key);
	if (!del || del->key != (trkey_t)key)
		return FALSE;
	inv_present[key] = 0;
	inv_live--;
	return TRUE;
}

static int inv_pick_free(void)
{
	int tries, k;
	for (tries = 0; tries < 32; tries++)
	{
		k = (int)(inv_rnd() % INV_MAX_KEY);
		if (!inv_present[k])
			return k;
	}
	return -1;
}

static int inv_pick_live(void)
{
	int tries, k;
	for (tries = 0; tries < 32; tries++)
	{
		k = (int)(inv_rnd() % INV_MAX_KEY);
		if (inv_present[k])
			return k;
	}
	return -1;
}

static BOOL cdsl_rbtreeDeleteInvariantTest(void)
{
	rbtreeRoot_t root;
	int i, k, op;
	unsigned int r;

	/* Phase A: audit repro - insert 1..10, delete 8 */
	inv_reset(&root);
	for (i = 1; i <= 10; i++)
		inv_insert(&root, i);
	if (!inv_delete(&root, 8))
	{
		PRINT_ERR("rbtree invariant test: delete of 8 failed\n");
		return FALSE;
	}
	if (inv_check(&root))
	{
		PRINT_ERR("rbtree invariant test: phase A (insert 1..10, delete 8)\n");
		return FALSE;
	}

	/* Phase B: 100 ascending inserts, delete evens then odds */
	inv_reset(&root);
	for (i = 0; i < TEST_SIZE; i++)
	{
		inv_insert(&root, i);
		if (inv_check(&root))
		{
			PRINT_ERR("rbtree invariant test: phase B insert %d\n", i);
			return FALSE;
		}
	}
	for (i = 0; i < TEST_SIZE; i += 2)
	{
		if (!inv_delete(&root, i) || inv_check(&root))
		{
			PRINT_ERR("rbtree invariant test: phase B delete %d\n", i);
			return FALSE;
		}
	}
	for (i = 1; i < TEST_SIZE; i += 2)
	{
		if (!inv_delete(&root, i) || inv_check(&root))
		{
			PRINT_ERR("rbtree invariant test: phase B odd delete %d\n", i);
			return FALSE;
		}
	}
	if (inv_live != 0 || root.entry != NULL)
	{
		PRINT_ERR("rbtree invariant test: phase B tree not empty\n");
		return FALSE;
	}

	/* Phase C: DeleteMin sweep, then DeleteMax sweep */
	inv_reset(&root);
	for (i = 0; i < 80; i++)
		inv_insert(&root, i);
	while (inv_live > 0)
	{
		rbtreeNode_t *del = cdsl_rbtreeDeleteMin(&root);
		if (!del)
		{
			PRINT_ERR("rbtree invariant test: phase C delmin null\n");
			return FALSE;
		}
		inv_present[(int)del->key] = 0;
		inv_live--;
		if (inv_check(&root))
		{
			PRINT_ERR("rbtree invariant test: phase C delmin\n");
			return FALSE;
		}
	}
	for (i = 80; i < INV_MAX_KEY; i++)
		inv_insert(&root, i);
	while (inv_live > 0)
	{
		rbtreeNode_t *del = cdsl_rbtreeDeleteMax(&root);
		if (!del)
		{
			PRINT_ERR("rbtree invariant test: phase C delmax null\n");
			return FALSE;
		}
		inv_present[(int)del->key] = 0;
		inv_live--;
		if (inv_check(&root))
		{
			PRINT_ERR("rbtree invariant test: phase C delmax\n");
			return FALSE;
		}
	}

	/* Phase D: 1500 interleaved random ops, n <= 120 */
	inv_reset(&root);
	for (op = 0; op < 1500; op++)
	{
		r = inv_rnd() % 100;
		if (r < 45 || inv_live >= INV_MAX_KEY - 8)
		{
			k = inv_pick_free();
			if (k >= 0)
				inv_insert(&root, k);
		}
		else if (r < 85)
		{
			k = inv_pick_live();
			if (k >= 0 && !inv_delete(&root, k))
			{
				PRINT_ERR("rbtree invariant test: phase D delete %d failed\n", k);
				return FALSE;
			}
		}
		else if (inv_live > 0)
		{
			rbtreeNode_t *del;
			if (inv_rnd() & 1)
				del = cdsl_rbtreeDeleteMin(&root);
			else
				del = cdsl_rbtreeDeleteMax(&root);
			if (!del)
			{
				PRINT_ERR("rbtree invariant test: phase D minmax null\n");
				return FALSE;
			}
			inv_present[(int)del->key] = 0;
			inv_live--;
		}
		if (inv_live == 0)
		{
			k = inv_pick_free();
			if (k >= 0)
				inv_insert(&root, k);
		}
		if (inv_check(&root))
		{
			PRINT_ERR("rbtree invariant test: phase D op %d\n", op);
			return FALSE;
		}
	}
	while (inv_live > 0)
	{
		rbtreeNode_t *del = cdsl_rbtreeDeleteMin(&root);
		if (!del)
		{
			PRINT_ERR("rbtree invariant test: phase D drain null\n");
			return FALSE;
		}
		inv_present[(int)del->key] = 0;
		inv_live--;
		if (inv_check(&root))
		{
			PRINT_ERR("rbtree invariant test: phase D drain\n");
			return FALSE;
		}
	}

	return TRUE;
}

BOOL cdsl_rbtreeDoTest(void) {
	rbtreeRoot_t root, aroot;
	if (!cdsl_rbtreeDeleteInvariantTest())
		return FALSE;
	cdsl_rbtreeRootInit(&root);
	cdsl_rbtreeRootInit(&aroot);

	keys[TEST_SIZE - 1] = TEST_SIZE + 1;
	cdsl_rbtreeNodeInit(&replace, keys[TEST_SIZE - 1]);
	int i = 0;
	int depth;
	depth = 0;
	for (i = 0; i < TEST_SIZE; i++) {
		if (i != TEST_SIZE - 1)
			keys[i] = i;
		cdsl_rbtreeNodeInit(&node_pool[i], keys[i]);
		cdsl_rbtreeInsert(&root, &node_pool[i],FALSE);
	}
	depth = cdsl_rbtreeMaxDepth(&root);
	__dev_log("Max Depth of New Red-Black Tree : %d @ N : %d\n",depth,i);
	cdsl_rbtreeUpdate(&root, &replace);
	if (cdsl_rbtreeLookup(&root, keys[TEST_SIZE - 1]) != &replace)
		return FALSE;
	if (cdsl_rbtreeSize(&root) != TEST_SIZE)
		return FALSE;
	rbtreeNode_t* delete_node;
	for (i = 0; i < TEST_SIZE; i++) {
		delete_node = NULL;
		__dev_log("\nkey : %d will be deleted!! \n\n",keys[i]);
		delete_node = cdsl_rbtreeDelete(&root, keys[i]);
		if (!delete_node) {
			__dev_log("null node detected !!\n");
			return FALSE;
		}
		if (delete_node->key != keys[i]) {
			__dev_log("key corrupted !!\n");
			return FALSE;
		}
		keys[i] = rand() % TEST_SIZE;
		cdsl_rbtreeNodeInit(delete_node, keys[i]);
		cdsl_rbtreeInsert(&root, delete_node,FALSE);
	}

	trkey_t key = 0;
	for (i = 0; i < TEST_SIZE; i++) {
		delete_node = NULL;
		delete_node = cdsl_rbtreeDeleteMin(&root);
		if (!delete_node) {
			__dev_log("null node detected !!\n");
			return FALSE;
		}
		if (key > delete_node->key) {
			__dev_log("not increasing order\n");
			return FALSE;
		}
		key = delete_node->key;
		cdsl_rbtreeNodeInit(delete_node, key);
		cdsl_rbtreeInsert(&aroot, delete_node, FALSE);
	}

	if (cdsl_rbtreeSize(&aroot) != TEST_SIZE) {
		__dev_log("some node is missed\n");
		return FALSE;
	}

	key = 0xffffffff;
	for (i = 0; i < TEST_SIZE; i++) {
		delete_node = NULL;
		delete_node = cdsl_rbtreeDeleteMax(&aroot);
		if(!delete_node) {
			__dev_log("unexptected null node !! \n");
			return FALSE;
		}
		if(key < delete_node->key) {
			__dev_log("not decreasing order\n");
			return FALSE;
		}
		key = delete_node->key;
	}

	if(cdsl_rbtreeTop(&aroot) != NULL)
		return FALSE;



	for (i = 0;i < TEST_SIZE; i++) {
		cdsl_rbtreeNodeInit(&node_pool[i], rand());
		cdsl_rbtreeInsert(&root, &node_pool[i], FALSE);
	}
	if (cdsl_rbtreeMaxDepth(&root) > 25) {
		PRINT_ERR("abnormal balancing failure %d\n", cdsl_rbtreeMaxDepth(&root));
		return FALSE;
	}

	for (i = 0;i < TEST_SIZE; i++) {
		delete_node = cdsl_rbtreeDeleteMin(&root);
		if(!delete_node) {
			PRINT_ERR("unexpected null node\n");
			return FALSE;
		}
	}

	if (cdsl_rbtreeSize(&root) > 0) {
		PRINT_ERR("unexpected non-empty tree\n");
		return FALSE;
	}

	// key collision test
	rbtreeNode_t* replace = NULL;
	cdsl_rbtreeNodeInit(&node_pool[0], 1);
	cdsl_rbtreeNodeInit(&node_pool[1], 1);
	if((replace = cdsl_rbtreeInsert(&root, &node_pool[0], TRUE))) {
		PRINT_ERR("unexpected replacement in set operation\n");
		return FALSE;
	}
	if(!(replace = cdsl_rbtreeInsert(&root, &node_pool[1], TRUE))) {
		PRINT_ERR("no replacement happens\n");
		return FALSE;
	}
	if(replace != &node_pool[0]) {
		PRINT_ERR("wrong replacement\n");
		return FALSE;
	}

	if(!cdsl_rbtreeConditionalLookup(&root, 1, is_match)) {
		PRINT_ERR("fail to condition match\n");
		return FALSE;
	}


	for(i = 0;i < SER_SIZE;i++) {
		cdsl_rbtreeNodeInit(&people[i].node, sbdm_hash((unsigned char*) names[i]));
		strcpy(people[i].name, names[i]);
		cdsl_rbtreeInsert(&aroot, &people[i].node, FALSE);
	}


	if(cdsl_rbtreeSize(&aroot) != SER_SIZE) {
		return FALSE;
	}
	file_serializer_t fser;
	file_serializerOpen(&fser, SERIALIZE_FILE_NAME);
	cdsl_rbtreeSerialize(&aroot, &fser, &callback);
	file_serializerClose(&fser);

	rbtreeRoot_t nroot;
	cdsl_rbtreeRootInit(&nroot);


	file_deserializer_t desr;
	if(file_deserializerOpen(&desr, SERIALIZE_FILE_NAME) != OK) {
		PRINT("OPEN Failed \n");
	}
	const cdsl_memoryMngt_t mmngt = GET_DEFAULT_MMNGT();
	cdsl_rbtreeDeserialize(&nroot, &desr, &mmngt);
	file_deserializerClose(&desr);

	if(cdsl_rbtreeCompare(&nroot, &aroot) != 0) {
		return FALSE;
	}

	person_t apeople[5];
	person_t npeople[5];
	const char* another_names[5] = {
			"Alice",
			"Bob",
			"Smith",
			"Sam",
			"Jack"
	};

	for(i = 0;i < 5;i++) {
		cdsl_rbtreeNodeInit(&apeople[i].node, sbdm_hash((unsigned char*) another_names[i]));
		cdsl_rbtreeNodeInit(&npeople[i].node, sbdm_hash((unsigned char*) another_names[i]));

		strcpy(apeople[i].name, another_names[i]);
		strcpy(npeople[i].name, another_names[i]);

		cdsl_rbtreeInsert(&aroot, &apeople[i].node, FALSE);
		cdsl_rbtreeInsert(&nroot, &npeople[i].node, FALSE);
	}

	if(cdsl_rbtreeCompare(&nroot, &aroot) != 0) {
		return FALSE;
	}

	cdsl_rbtreeDeleteMin(&aroot);
	if(cdsl_rbtreeCompare(&nroot, &aroot) == 0) {
		return FALSE;
	}

	return TRUE;
}



static DECLARE_SERIALIZER_ON_ERROR(onSerError) {

}

static DECLARE_SERIALIZER_ON_NODE(onSerNode) {
	person_t* person = container_of(node, person_t, node);
	*size = offsetof(person_t, name) + (strlen(person->name) * sizeof(char));
	if((*size % 2) != 0) {
		*size += 1;
	}
	return (void*) node;
}

static DECLARE_SERIALIZER_ON_COMPLETE(onSerDone) {
	// NOP
}



static BOOL is_match(base_treeNode_t* node, trkey_t key) {
	return node->key == key;
}

