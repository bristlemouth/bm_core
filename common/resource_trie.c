#include "resource_trie.h"
#include "bm_config.h"
#include "bm_os.h"
#include <assert.h>
#include <stddef.h>
#include <string.h>

#ifndef bm_max_resource_trie_nodes
#define bm_max_resource_trie_nodes 128
#endif

#ifndef bm_resource_segments_size
#define bm_resource_segments_size (bm_max_resource_trie_nodes * 64)
#endif

#define is_separator(t) (*t == '/')
#define segment_obj_size (sizeof(SegmentObj))

typedef bool (*MatchCb)(ResourceTrieElement *current, void *arg);

struct ExactMatchCtx;

typedef BmErr (*ExactMatchCb)(struct ExactMatchCtx *ctx,
                              ResourceTrieRoot *root);
typedef BmErr (*PartialMatchCb)(struct ExactMatchCtx *ctx,
                                ResourceTrieElement *child,
                                BmTopicLength shared_len);

typedef struct ExactMatchCtx {
  ResourceTrieElement *current;
  ResourceTrieElement *parent;
  const struct {
    ExactMatchCb exact;
    PartialMatchCb partial;
  } cb;
  void *arg;
  bool found;
} ExactMatchCtx;

typedef struct {
  ResourceTrieElement *current;
  bool topic_wildcard;
  uint16_t match_length;
  BmTopicLength topic_length;
} WildcardMatchCtx;

typedef struct {
  uint32_t element_idx : 22;
  uint32_t length : 9;
  uint32_t valid : 1;
} SegmentObj;

static_assert(sizeof(SegmentObj) == 4, "SegmentObj invalid size");

typedef struct {
  char segments[bm_resource_segments_size];
  uint32_t offset;
} SegmentPool;

typedef struct {
  ResourceTrieElement elements[bm_max_resource_trie_nodes];
  uint32_t next_idx;
} ElementPool;

struct MemoryCtx {
  ElementPool elements;
  SegmentPool segments;
};

static struct MemoryCtx memory = {0};

static void compress_segments(void) {
  SegmentPool *pool = &memory.segments;
  uint32_t read = 0, write = 0;
  printf("here!\n");

  while (read < pool->offset) {
    char *r = &pool->segments[read];
    SegmentObj obj;
    memcpy(&obj, r, segment_obj_size);
    uint32_t size = segment_obj_size + obj.length;
    if (obj.valid) {
      ResourceTrieElement *element = &memory.elements.elements[obj.element_idx];
      char *w = (char *)&pool->segments[write];
      memmove(w, r, size);
      element->segment = w + segment_obj_size;
      write += size;
    }
    read += size;
  }
  pool->offset = write;
}

static bool reserve_segment(uint16_t size) {
  SegmentPool *pool = &memory.segments;
  uint32_t left = bm_resource_segments_size - pool->offset;
  if (size > left) {
    compress_segments();
    left = bm_resource_segments_size - pool->offset;
  }
  return size <= left;
}

static char *alloc_segment(ResourceTrieElement *element, uint16_t length) {
  SegmentPool *pool = &memory.segments;
  uint16_t to_alloc = segment_obj_size + length;
  if (!reserve_segment(to_alloc)) {
    return NULL;
  }

  SegmentObj obj = {
      .element_idx = element - memory.elements.elements,
      .length = length,
      .valid = true,
  };
  char *w = &pool->segments[pool->offset];
  memcpy(w, &obj, segment_obj_size);
  pool->offset += to_alloc;

  return w + segment_obj_size;
}

static void free_segment(const char *segment) {
  if (!segment) {
    return;
  }

  SegmentObj obj;
  char *obj_loc = (char *)segment - segment_obj_size;
  memcpy(&obj, obj_loc, segment_obj_size);
  uint16_t to_free = segment_obj_size + obj.length;

  obj.valid = false;
  memcpy(obj_loc, &obj, segment_obj_size);

  SegmentPool *pool = &memory.segments;
  if (obj_loc + to_free == &pool->segments[pool->offset]) {
    pool->offset -= to_free;
  }
}

static ResourceTrieElement *alloc_resource(void) {
  ElementPool *pool = &memory.elements;
  ResourceTrieElement *ret = NULL;

  for (uint32_t i = 0; i < bm_max_resource_trie_nodes; i++) {
    ret = &pool->elements[pool->next_idx];
    if (!ret->segment) {
      // This is a free resource!
      break;
    }
    ret = NULL;
    pool->next_idx++;
    pool->next_idx %= bm_max_resource_trie_nodes;
  }

  return ret;
}

static void free_resource(ResourceTrieElement *element) {
  if (!element) {
    return;
  }

  *element = (ResourceTrieElement){0};
}

static const char *increment_past_separator(const char *topic) {
  while (is_separator(topic)) {
    topic++;
  }
  return topic;
}

static inline bool topic_has_wildcard(const char *topic, BmTopicLength len) {
  return (memchr(topic, '*', len) != NULL) || (memchr(topic, '?', len) != NULL);
}

static ResourceTrieElement *alloc_element(const char *segment,
                                          BmTopicLength segment_length) {
  ResourceTrieElement *element = alloc_resource();
  if (!element) {
    return NULL;
  }

  uint32_t segment_size = segment_length + 1;
  *element = (ResourceTrieElement){0};
  element->segment = alloc_segment(element, segment_size);
  if (!element->segment) {
    free_resource(element);
    return NULL;
  }
  strncpy((void *)element->segment, segment, segment_length);
  ((char *)element->segment)[segment_length] = '\0';
  element->resource_id = invalid_resource_id;
  element->segment_length = segment_length;

  return element;
}

static void free_element(ResourceTrieElement *element) {
  free_segment(element->segment);
  free_resource(element);
}

static void add_child(ResourceTrieElement *parent, ResourceTrieElement *child,
                      ResourceTrieElement *check) {
  // If child is direct ll pointer set to child
  if (parent->children == check) {
    parent->children = child;
    return;
  }

  // Iterate through childrent and set new sibling
  ResourceTrieElement *tmp = parent->children;
  while (tmp->sibling != check) {
    tmp = tmp->sibling;
  }

  tmp->sibling = child;
}

static inline void copy_and_increment_segment(char **new, const char *old,
                                              BmTopicLength length) {
  BmTopicLength max_copy = bm_min(length, BM_TOPIC_MAX_LEN);
  strncpy(*new, old, max_copy);
  *new += max_copy;
}

static bool check_and_compress(ResourceTrieRoot *root,
                               ResourceTrieElement *parent) {
  ResourceTrieElement *child = parent->children;

  // Only compress elements that are passthrough and have single children
  bool has_children = !child || child->sibling;
  bool parent_has_resource = parent->resource_id != invalid_resource_id;
  bool is_root = parent == &root->element;

  if (has_children || is_root || parent_has_resource) {
    return false;
  }

  // Update the segment topic
  BmTopicLength child_length = child->segment_length;
  BmTopicLength parent_length = parent->segment_length;

  // Add 1 for separator
  uint32_t combined_length = child_length + parent_length + 1;
  char *new_segment = alloc_segment(parent, combined_length + 1);
  if (!new_segment) {
    return false;
  }
  const char *segment_begin = new_segment;

  copy_and_increment_segment(&new_segment, parent->segment, parent_length);
  *new_segment = '/';
  new_segment++;
  copy_and_increment_segment(&new_segment, child->segment, child_length);
  *new_segment = '\0';

  const char *old_parent_segment = parent->segment;
  ResourceTrieElement *sibling = parent->sibling;
  *parent = *child;
  // Child segment will be freed in free_element
  parent->segment = segment_begin;
  parent->segment_length = combined_length;
  parent->sibling = sibling;

  free_segment(old_parent_segment);
  free_element(child);

  return true;
}

static void remove_child(ResourceTrieRoot *root, ResourceTrieElement *parent,
                         ResourceTrieElement *current) {

  if (current->children) {
    // If there are children under this element see if child can be compressed
    bool compressed = check_and_compress(root, current);

    // Could not compress, but resource is now a passthrough element
    if (!compressed) {
      current->resource_id = invalid_resource_id;
      current->port_mask = 0;
      current->local_interest = 0;
      current->wildcard_port_mask = 0;
      current->wildcard_interest = 0;
    }
  } else if (parent->children == current) {
    // If current is direct child set child pointer to sibling
    parent->children = current->sibling;
    free_element(current);
  } else {
    // Current must be a sibling
    ResourceTrieElement *tmp = parent->children;
    while (tmp->sibling != current) {
      tmp = tmp->sibling;
    }
    tmp->sibling = current->sibling;
    free_element(current);
  }
}

static BmTopicLength calculate_shared_segments(const char *topic,
                                               BmTopicLength topic_len,
                                               const char *segment,
                                               BmTopicLength *shared_length) {
  BmTopicLength segments = 0;
  BmTopicLength length = 0;
  char t_c = *topic;
  char t_s = *segment;
  BmTopicLength max_len = bm_min(topic_len, BM_TOPIC_MAX_LEN);

  while (length < max_len && t_c && t_s && t_c == t_s) {
    length++;
    if (t_c == '/') {
      segments++;
    }
    t_c = topic[length];
    t_s = segment[length];
  }

  *shared_length = length;

  return segments;
}

static bool segment_consumed(const char *topic,
                             const ResourceTrieElement *current,
                             BmTopicLength remaining,
                             BmTopicLength *shared_length,
                             BmTopicLength *shared_segments) {
  BmTopicLength segment_length = current->segment_length;
  const char *segment = current->segment;

  *shared_segments =
      calculate_shared_segments(topic, remaining, segment, shared_length);
  const char *sep = memchr(topic, '/', remaining);
  BmTopicLength topic_span = sep ? (BmTopicLength)(sep - topic) : remaining;

  // Full segment consumed
  if (segment_length >= topic_span && *shared_length == segment_length) {
    return true;
  }

  // If the length does not span to the next separator
  bool topic_separator = is_separator(&topic[*shared_length]);
  bool segment_separator = is_separator(&segment[*shared_length]);
  if (!topic_separator && !segment_separator && *shared_segments) {
    // Walk back to the next separator
    while (*shared_length > 0 && topic[*shared_length] != '/') {
      *shared_length = uint_safe_decrement(*shared_length);
    }
  }

  return false;
}

static void stack_push(ResourceTrieStack *stack, BmTopicLength *sp,
                       ResourceTrieElement *element, BmTopicLength path_len) {
  stack[*sp].element = element;
  stack[*sp].path_len = path_len;
  (*sp)++;
}

static void stack_pop(ResourceTrieStack *stack, BmTopicLength *sp,
                      ResourceTrieElement **element, uint16_t *path_len) {
  *sp = uint_safe_decrement(*sp);
  *element = stack[*sp].element;
  if (path_len) {
    *path_len = stack[*sp].path_len;
  }
}

static void stack_peek(ResourceTrieStack *stack, BmTopicLength sp,
                       ResourceTrieElement **element, uint16_t *path_len) {
  *element = stack[sp].element;
  if (path_len) {
    *path_len = stack[sp].path_len;
  }
}

static bool wildcard_process(ResourceTrieRoot *root, const char *topic,
                             MatchCb cb, void *arg, WildcardMatchCtx ctx) {
  ResourceTrieElement *current = ctx.current;

  // Check match at entries with valid resource_id
  if (current->resource_id != invalid_resource_id) {
    bool matched;
    if (current->is_wildcard) {
      matched = bm_wildcard_match(topic, ctx.topic_length, root->match_str,
                                  ctx.match_length);
    } else if (ctx.topic_wildcard) {
      matched = bm_wildcard_match(root->match_str, ctx.match_length, topic,
                                  ctx.topic_length);
    } else {
      matched = !strncmp(root->match_str, topic, BM_TOPIC_MAX_LEN);
    }

    if (matched && cb(current, arg)) {
      return true;
    }
  }

  return false;
}

static inline void remove_match_string_segment(ResourceTrieRoot *root,
                                               WildcardMatchCtx *ctx) {
  BmTopicLength segment_length = ctx->current->segment_length;

  // Remove the added segment and separator from the path
  ctx->match_length -= segment_length;
  ctx->match_length = uint_safe_decrement(ctx->match_length);
  memset(&root->match_str[ctx->match_length], 0, segment_length + 1);
}

static void match_wildcard(ResourceTrieRoot *root, const char *topic,
                           BmTopicLength len, MatchCb cb, void *arg) {

  const char *topic_start = topic;
  topic = increment_past_separator(topic);
  len -= (BmTopicLength)(topic - topic_start);

  WildcardMatchCtx ctx = {
      .current = root->element.children,
      .match_length = 0,
      .topic_length = len,
      .topic_wildcard = topic_has_wildcard(topic, len),
  };
  BmTopicLength sp = 0;
  ResourceTrieStack *stack = root->stack;

  while (ctx.current || sp) {
    while (ctx.current != NULL) {
      BmTopicLength segment_length = ctx.current->segment_length;
      // Add separator between segments
      if (ctx.match_length > 0) {
        if (ctx.match_length > BM_TOPIC_MAX_LEN) {
          break;
        }
        root->match_str[ctx.match_length++] = '/';
      }

      // Skip if segment would overflow buffer
      if (ctx.match_length + segment_length > BM_TOPIC_MAX_LEN) {
        break;
      }
      // Copy segment into match_str at parent offset
      memcpy(&root->match_str[ctx.match_length], ctx.current->segment,
             segment_length);
      ctx.match_length += segment_length;
      root->match_str[ctx.match_length] = '\0';

      if (ctx.current->children) {
        // Push the element onto the stack
        stack_push(stack, &sp, ctx.current, ctx.match_length);
        ctx.current = ctx.current->children;
      } else {
        // Process leaf node
        if (wildcard_process(root, topic, cb, arg, ctx)) {
          return;
        }

        remove_match_string_segment(root, &ctx);
        ctx.current = ctx.current->sibling;
      }
    }

    if (sp) {
      stack_pop(stack, &sp, &ctx.current, &ctx.match_length);

      if (wildcard_process(root, topic, cb, arg, ctx)) {
        return;
      }
      remove_match_string_segment(root, &ctx);
      ctx.current = ctx.current->sibling;
    }
  }

  return;
}

static BmErr exact_match(ResourceTrieRoot *root, const char **topic,
                         BmTopicLength len, ExactMatchCtx *ctx) {
  ctx->current = &root->element;
  const char *topic_local = *topic;
  ctx->found = false;

  topic_local = increment_past_separator(topic_local);
  BmTopicLength remaining = len - (topic_local - *topic);

  while (remaining) {
    ctx->found = false;

    ResourceTrieElement *child = ctx->current->children;
    while (child) {

      BmTopicLength shared_length = 0;
      BmTopicLength shared_segments = 0;
      if (segment_consumed(topic_local, child, remaining, &shared_length,
                           &shared_segments)) {
        if (ctx->cb.exact) {
          ctx->cb.exact(ctx, root);
        }
        topic_local += child->segment_length;
        topic_local = increment_past_separator(topic_local);
        ctx->parent = ctx->current;
        ctx->current = child;
        ctx->found = true;
        break;
      }

      if (!shared_segments) {
        child = child->sibling;
        continue;
      }

      if (!ctx->cb.partial) {
        break;
      }

      BmErr err = ctx->cb.partial(ctx, child, shared_length);
      if (err != BmOK) {
        return err;
      }
      topic_local += shared_length;
      topic_local = increment_past_separator(topic_local);
      ctx->found = true;
      break;
    }

    // Calculate the remaining bytes
    remaining = len - (topic_local - *topic);

    if (!ctx->found) {
      break;
    }
  }

  *topic = topic_local;
  return BmOK;
}

static ResourceTrieElement *split_element(ResourceTrieElement *parent,
                                          ResourceTrieElement *child,
                                          BmTopicLength split_length) {
  if (!reserve_segment(child->segment_length + 2 * segment_obj_size)) {
    return NULL;
  }

  const char *prefix = child->segment;

  // Assign suffix to original segment
  const char *suffix = &prefix[split_length];
  suffix = increment_past_separator(suffix);
  BmTopicLength suffix_len = strlen(suffix) + 1;

  char *tmp_segment = alloc_segment(child, suffix_len);
  if (!tmp_segment) {
    return NULL;
  }

  strncpy((void *)tmp_segment, suffix, suffix_len);

  // Get rid of separator if it is the last match lengthed item
  if (prefix[split_length - 1] == '/') {
    split_length--;
  }
  // Create the split element which will have the prefix
  ResourceTrieElement *split = alloc_element(prefix, split_length);
  if (!split) {
    free_segment(tmp_segment);
    return NULL;
  }

  free_segment(child->segment);
  child->segment = tmp_segment;
  child->segment_length = suffix_len - 1;

  // Preserve child's sibling chain at the parent level
  split->sibling = child->sibling;
  child->sibling = NULL;

  // Set split to point to original child
  add_child(split, child, NULL);

  add_child(parent, split, child);

  return split;
}

static bool concrete_topic_update(ResourceTrieElement *current, void *arg) {
  ResourceTrieElement *new = (ResourceTrieElement *)arg;

  if (current == new || current->resource_id == invalid_resource_id) {
    return false;
  }

  new->wildcard_port_mask |= current->port_mask;
  new->wildcard_interest |= current->local_interest;

  return false;
}

static bool match_topic_update(ResourceTrieElement *current, void *arg) {
  ResourceTrieElement *new = (ResourceTrieElement *)arg;

  // Only non-wildcard topics should be updated
  bool passthrough_topic = current->resource_id == invalid_resource_id;
  if (current == new || current->is_wildcard || passthrough_topic) {
    return false;
  }

  current->wildcard_port_mask |= new->port_mask;
  current->wildcard_interest |= new->local_interest;

  return false;
}

static BmErr split_topic(ExactMatchCtx *ctx, ResourceTrieElement *child,
                         BmTopicLength shared_len) {
  // Partial segment consumed split topic
  ResourceTrieElement *split = split_element(ctx->current, child, shared_len);
  if (!split) {
    return BmENOMEM;
  }
  ctx->parent = ctx->current;
  ctx->current = split;

  return BmOK;
}

/*!
 @brief Add an element to the resource trie

 @details Has the ability to split elements if the current topic being added
          is a substring of another compressed element's segment, i.e:
            - topic added = "sensor/temperature"
            - element segment = "sensor/temperature/raw"
          When topics are successfully added:
            - If the topic is concrete (does not contain a wildcard character),
              the trie is searched for all matching wildcard resources, for 
              every match the following is updated:
                1. The concrete topic's `wildcard_port_mask` is OR'd with the 
                   wildcard resource's `port_mask`
                2. The concrete topic's `wildcard_interest` is OR'd with the
                   wildcard resource's `local_interest`
            - If the topic contains a wildcard character the trie is searched
              for all matching concrete resources, for every match the following
              is updated:
                1. The concrete topic's `wildcard_port_mask` is OR'd with the 
                   wildcard resource's `port_mask`
                2. The concrete topic's `wildcard_interest` is OR'd with the
                   wildcard resource's `local_interest`
            A successfully created/found element is stored in the root->result
            member.

 @param root Root instance for the resource trie
 @param topic Topic to add (or update if it already exists)
 @param len Length of topic in bytes
 @param resource_id Resource ID associated with the topic
 @param port_mask Port mask associated with the topic
 @param local_interest Whether or not there is a local interest in the topic

 @return BmOK on success
         BmEINVAL on invalid input arguments
         BmENOMEM if there is invalid memory in the system
 */
BmErr resource_trie_add(ResourceTrieRoot *root, const char *topic,
                        BmTopicLength len, uint32_t resource_id,
                        uint16_t port_mask, bool local_interest) {
  if (!root || !topic || resource_id > max_resource_id || !len) {
    return BmEINVAL;
  }

  memset(&root->result, 0, sizeof(ResourceTrieMatchResult));

  const char *topic_start = topic;
  topic = increment_past_separator(topic);
  uint16_t len_check = bm_strnlen(topic, len);
  if (!len_check) {
    return BmEINVAL;
  }

  ExactMatchCtx ctx = {
      .current = NULL,
      .parent = NULL,
      .cb.exact = NULL,
      .cb.partial = split_topic,
      .arg = NULL,
      .found = false,
  };

  // Computed length here as topic pointer is update in increment_past_separator
  BmErr err = exact_match(root, &topic, len_check, &ctx);
  if (err != BmOK) {
    return err;
  }

  bool found = ctx.found;
  ResourceTrieElement *current = ctx.current;
  // Update variables if found
  if (found) {
    root->result.count = 1;
    root->result.matches[0] = current;
    current->resource_id = resource_id;
    current->port_mask = port_mask;
    current->local_interest = local_interest;
    return BmOK;
  }

  // If not found:
  // - create a new element
  // - add it as a child to the current element
  // - assign associated variables
  BmTopicLength remaining = len - (topic - topic_start);
  ResourceTrieElement *new = alloc_element(topic, remaining);
  if (!new) {
    return BmENOMEM;
  }

  add_child(current, new, NULL);

  new->resource_id = resource_id;
  new->port_mask = port_mask;
  new->local_interest = local_interest;

  // Update elements in the resource trie based on the topic type
  new->is_wildcard = topic_has_wildcard(topic_start, len);
  MatchCb cb = concrete_topic_update;
  if (new->is_wildcard) {
    cb = match_topic_update;
  }

  match_wildcard(root, topic_start, len, cb, new);

  root->result.count = 1;
  root->result.matches[0] = new;

  return BmOK;
}

static bool match_result_update(ResourceTrieElement *current, void *arg) {
  ResourceTrieMatchResult *result = (ResourceTrieMatchResult *)arg;

  if (current->resource_id != invalid_resource_id) {
    result->matches[result->count++] = current;
  }

  if (result->count >= array_size(result->matches)) {
    return true;
  }

  return false;
}

/*!
 @brief Matches topic to elements in resource trie

 @details Successfully matched elements are stored in the root->result member.
          Up to max_trie_matches can be stored in the result.
          The resource trie is searched with an iterative in-order walk
          (Depth First Search). Reconstructs each node's full topic path in
          root->match_str and compares against the query topic.

 @see ResourceTrieMatchResult

 @param root Root instance for the resource trie
 @param topic Topic to match against

 @return BmOK on success, even if no matches are found
         BmEINVAL on invalid input arguments
 */
BmErr resource_trie_match(ResourceTrieRoot *root, const char *topic,
                          BmTopicLength len) {
  if (!root || !topic || !len) {
    return BmEINVAL;
  }

  memset(&root->result, 0, sizeof(ResourceTrieMatchResult));

  match_wildcard(root, topic, len, match_result_update, &root->result);

  return BmOK;
}

/*!
 @brief Matches topic to exact element in resource trie

 @details A successfully matched element is stored in the root->result member.
          This matches a topic string exactly, meaning it will not also match
          wildcard topics.

 @see ResourceTrieMatchResult

 @param root Root instance for the resource trie
 @param topic Topic to match against

 @return BmOK on success, even if no matches are found
         BmEINVAL on invalid input arguments
 */
BmErr resource_trie_match_exact(ResourceTrieRoot *root, const char *topic,
                                BmTopicLength len) {
  if (!root || !topic || !len) {
    return BmEINVAL;
  }

  memset(&root->result, 0, sizeof(ResourceTrieMatchResult));

  ExactMatchCtx ctx = {0};
  BmErr err = exact_match(root, &topic, len, &ctx);
  if (err != BmOK) {
    return err;
  }

  bool found = ctx.found;
  ResourceTrieElement *current = ctx.current;
  if (found) {
    root->result.count = 1;
    root->result.matches[0] = current;
  }

  return BmOK;
}

static bool get_path(ResourceTrieElement *current, void *arg) {
  ResourceTrieElement *match = (ResourceTrieElement *)arg;

  if (current == match) {
    return true;
  }

  return false;
}

static BmErr track_ancestry(ExactMatchCtx *ctx, ResourceTrieRoot *root) {
  BmTopicLength *sp = (BmTopicLength *)ctx->arg;
  stack_push(root->stack, sp, ctx->current, 0);
  return BmOK;
}

/*!
 @brief Remove element in resource trie

 @details Searches trie for exact element to remove. If topic to remove has a
          wildcard character in it, the matching concrete resource will have 
          their wildcard_port_mask and local_interest cleared of the bits
          shared with the removed resource, pending no other matching resources
          share the same bits.

 @param root Root instance for the resource trie
 @param topic Topic to remove resource for

 @return BmOK on success
         BmEINVAL on invalid input arguments
         BmENODATA if there were no elements that matched the desired topic
 */
BmErr resource_trie_remove(ResourceTrieRoot *root, const char *topic,
                           BmTopicLength len) {
  if (!root || !topic || !len) {
    return BmEINVAL;
  }
  BmErr err;
  uint16_t remove_mask = 0;
  uint8_t remove_local_interest = 0;

  BmTopicLength sp = 0;
  ExactMatchCtx ctx = {
      .current = NULL,
      .parent = NULL,
      .cb = {.exact = track_ancestry, .partial = NULL},
      .arg = &sp,
      .found = false,
  };
  const char *t = topic;
  err = exact_match(root, &t, len, &ctx);
  if (err != BmOK) {
    return err;
  }
  bool found = ctx.found;
  ResourceTrieElement *current = ctx.current;
  ResourceTrieElement *parent = ctx.parent;

  // Remove and delete the element if found
  if (found) {
    // Determine which bits are now orphaned and invalidate the resource ID
    remove_mask = current->port_mask;
    remove_local_interest = current->local_interest;
    current->resource_id = invalid_resource_id;

    remove_child(root, parent, current);

    while (sp) {
      stack_pop(root->stack, &sp, &parent, NULL);

      if (!check_and_compress(root, parent)) {
        break;
      }
    }

    // Strip concrete nodes of wildcard interests
    bool is_wildcard = topic_has_wildcard(topic, len);
    if (is_wildcard) {
      resource_trie_match(root, topic, len);

      ResourceTrieMatchResult *result = &root->result;

      // Search all concrete patterns and strip the bits
      for (uint16_t i = 0; i < result->count; i++) {
        ResourceTrieElement *match = result->matches[i];
        if (match->is_wildcard) {
          continue;
        }

        // Concrete topic will clear bits if
        match->wildcard_port_mask &= ~remove_mask;
        match->wildcard_interest &= ~remove_local_interest;

        // Leverage obtaining the root->match_str
        match_wildcard(root, topic, len, get_path, match);

        // Update topic in case other wildcard share the same port mask and local interest
        match_wildcard(root, root->match_str,
                       bm_strnlen(root->match_str, BM_TOPIC_MAX_LEN),
                       concrete_topic_update, match);
      }
    }

    return BmOK;
  }

  return BmENODATA;
}

/*!
 @brief Purge the trie of all elements

 @details Mostly useful for testing.

 @param root Root instance for the resource trie

 @return BmOK on success
         BmEINVAL on invalid input arguments
 */
BmErr resource_trie_purge(ResourceTrieRoot *root) {
  if (!root) {
    return BmEINVAL;
  }

  BmTopicLength sp = 0;
  ResourceTrieStack *stack = root->stack;
  ResourceTrieElement *current = root->element.children;
  ResourceTrieElement *parent = &root->element;

  while (current || sp) {
    while (current != NULL) {
      if (current->children) {
        stack_push(stack, &sp, current, 0);
        parent = current;
        current = current->children;
      } else {
        ResourceTrieElement *tmp_element = current->sibling;
        remove_child(root, parent, current);
        current = tmp_element;
      }
    }

    if (sp) {
      stack_pop(stack, &sp, &current, NULL);
      if (sp) {
        stack_peek(stack, sp - 1, &parent, NULL);
      } else {
        parent = &root->element;
      }
      ResourceTrieElement *tmp_element = current->sibling;
      remove_child(root, parent, current);
      current = tmp_element;
    }
  }

  return BmOK;
}
