#include "job.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "video/aux.h"
#include "video/input.h"

nv_job* nv_job_create(void) {
   nv_job* job = calloc(1, sizeof *job);
   if (!job) {
      return NULL;
   }
   atomic_init(&job->refs, 1);
   return job;
}

void nv_job_ref(nv_job* job) {
   if (job) {
      atomic_fetch_add_explicit(&job->refs, 1, memory_order_relaxed);
   }
}

void nv_job_cancel_channel_reservations(nv_job* job) {
   if (!job) {
      return;
   }
   for (unsigned i = 0; i < job->channel_reservation_count && i < 3; ++i) {
      channel_reservation_cancel(&job->channel_reservations[i]);
   }
   channel_reservation_cancel(&job->copy_reservation);
   channel_reservation_cancel(&job->aux_clear_reservation);
}

void nv_job_unref(nv_job* job) {
   if (!job || atomic_fetch_sub_explicit(&job->refs, 1, memory_order_acq_rel) != 1) {
      return;
   }
   nv_job_cancel_channel_reservations(job);
   nv_job_release_dependencies(job);
   if (job->release_backend) {
      job->release_backend(job);
   } else {
      free(job->backend);
   }
   job->backend = NULL;
   if (job->input) {
      nv_decoder_input_release(job->input);
      job->input = NULL;
   }
   if (job->aux) {
      nv_decoder_aux_unref(job->aux);
      job->aux = NULL;
   }
   nv_fence_clear(&job->decode_fence);
   nv_fence_clear(&job->completion);
   for (unsigned i = 0; i < NV_JOB_MAX_TARGETS; ++i) {
      nv_fence_clear(&job->target_fences[i]);
   }
   for (unsigned i = 0; i < job->storage_count; ++i) {
      surface_storage_unref(job->storages[i]);
   }
   for (unsigned i = 0; i < job->target_count; ++i) {
      surface_unref(job->targets[i]);
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      surface_unref(job->references[i]);
   }
   if (job->ctx && job->context_unref) {
      job->context_unref(job->ctx);
   }
   free(job);
}

int nv_job_add_surface(nv_job* job, nv_surface* surface) {
   if (!job || !surface) {
      return -EINVAL;
   }
   /* Target slots have their own strong pins; reference slots are separate. */
   if (job->target_count < NV_JOB_MAX_TARGETS && job->targets[job->target_count] == NULL) {
      surface_ref(surface);
      job->targets[job->target_count] = surface;
      ++job->target_count;
      return 0;
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (job->references[i] == NULL) {
         surface_ref(surface);
         job->references[i] = surface;
         return 0;
      }
   }
   return -ENOSPC;
}

int nv_job_add_storage(nv_job* job, nv_surface_storage* storage) {
   if (!job || !storage) {
      return -EINVAL;
   }
   if (job->storage_count >= NV_JOB_MAX_STORAGES) {
      return -ENOSPC;
   }
   surface_storage_ref(storage);
   job->storages[job->storage_count++] = storage;
   return 0;
}

int nv_job_add_dependency(nv_job* job, nv_job* dependency) {
   if (!job || !dependency || job == dependency) {
      return -EINVAL;
   }
   for (unsigned i = 0; i < job->dependency_count; ++i) {
      if (job->dependencies[i] == dependency) {
         return 0;
      }
   }
   if (job->dependency_count >= NV_MAX_REFERENCES + 2) {
      return -ENOSPC;
   }
   nv_job_ref(dependency);
   job->dependencies[job->dependency_count++] = dependency;
   return 0;
}

void nv_job_release_dependencies(nv_job* job) {
   if (!job) {
      return;
   }
   for (unsigned i = 0; i < job->dependency_count; ++i) {
      nv_job_unref(job->dependencies[i]);
      job->dependencies[i] = NULL;
   }
   job->dependency_count = 0;
}

const nv_fence* nv_job_target_fence(const nv_job* job, unsigned index) {
   if (!job || index >= NV_JOB_MAX_TARGETS) {
      return NULL;
   }
   if (nv_fence_valid(&job->target_fences[index])) {
      return &job->target_fences[index];
   }
   if (nv_fence_valid(&job->completion)) {
      return &job->completion;
   }
   if (nv_fence_valid(&job->decode_fence)) {
      return &job->decode_fence;
   }
   return NULL;
}

void nv_job_registry_init(nv_job_registry* registry) {
   if (!registry) {
      return;
   }
   memset(registry, 0, sizeof *registry);
   pthread_mutex_init(&registry->lock, NULL);
}

void nv_job_registry_fini(nv_job_registry* registry) {
   if (!registry) {
      return;
   }
   pthread_mutex_lock(&registry->lock);
   nv_job* job = registry->head;
   registry->head = NULL;
   pthread_mutex_unlock(&registry->lock);
   while (job) {
      nv_job* next = job->next;
      job->next = NULL;
      nv_job_unref(job);
      job = next;
   }
   pthread_mutex_destroy(&registry->lock);
   memset(registry, 0, sizeof *registry);
}

uint64_t nv_job_registry_add(nv_job_registry* registry, nv_job* job) {
   if (!registry || !job) {
      return 0;
   }
   pthread_mutex_lock(&registry->lock);
   uint64_t id = ++registry->next_id;
   if (!id) {
      id = ++registry->next_id;
   }
   job->id = id;
   nv_job_ref(job); /* registry list owns one reference */
   job->next = registry->head;
   registry->head = job;
   pthread_mutex_unlock(&registry->lock);
   return id;
}

nv_job* nv_job_registry_get(nv_job_registry* registry, uint64_t id) {
   if (!registry || !id) {
      return NULL;
   }
   pthread_mutex_lock(&registry->lock);
   nv_job* found = NULL;
   for (nv_job* job = registry->head; job; job = job->next) {
      if (job->id == id) {
         found = job;
         nv_job_ref(found);
         break;
      }
   }
   pthread_mutex_unlock(&registry->lock);
   return found;
}

bool nv_job_registry_remove(nv_job_registry* registry, nv_job* job) {
   if (!registry || !job) {
      return false;
   }
   pthread_mutex_lock(&registry->lock);
   nv_job** link = &registry->head;
   while (*link && *link != job) {
      link = &(*link)->next;
   }
   bool found = *link != NULL;
   if (found) {
      *link = job->next;
      job->next = NULL;
   }
   pthread_mutex_unlock(&registry->lock);
   if (found) {
      nv_job_unref(job); /* drop the list reference */
   }
   return found;
}
