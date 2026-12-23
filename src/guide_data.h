#ifndef DYN_GUIDE_DATA_H
#define DYN_GUIDE_DATA_H

#include <stddef.h>

typedef struct {
  const char *topic;
  const char *summary;
  const char *const *page;
} DynGuideTopic;

extern const DynGuideTopic dyn_guide_topics[];
extern const size_t dyn_guide_topic_count;

#endif
