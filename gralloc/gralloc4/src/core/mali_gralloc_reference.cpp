/*
 * Copyright (C) 2016, 2018-2020 ARM Limited. All rights reserved.
 *
 * Copyright (C) 2008 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * You may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "mali_gralloc_reference.h"

#include <android-base/thread_annotations.h>
#include <hardware/gralloc1.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>

#include "allocator/mali_gralloc_ion.h"
#include "allocator/mali_gralloc_shared_memory.h"
#include "mali_gralloc_buffer.h"
#include "mali_gralloc_bufferallocation.h"
#include "mali_gralloc_reference.h"

class BufferManager {
private:
    // This struct for now is just for validation and reference counting. When we
    // are sure that private_handle_t::bases is not being used outside gralloc, this
    // should become the only place where address mapping is maintained and can be
    // queried from.
    struct MappedData {
        void *bases[MAX_PLANES] = {};
        uint64_t alloc_sizes[MAX_PLANES] = {};
        uint64_t ref_count = 0;
        uint64_t locked_ref_count = 0;
        int fd_count = 0;
    };

    BufferManager() = default;

    std::mutex lock;
    std::map<const private_handle_t *, std::unique_ptr<MappedData>> buffer_map GUARDED_BY(lock);

    static bool dmabuf_sanity_check(const private_handle_t *hnd) {
        auto check_size = [](int fd, uint64_t expected_size) {
            const off64_t size = lseek64(fd, 0, SEEK_END);
            if (size >= 0 && static_cast<uint64_t>(size) < expected_size) {
                MALI_GRALLOC_LOGE("DMA-BUF fd %d is smaller than the expected size %" PRIu64,
                                  fd, expected_size);
                return false;
            }
            return true;
        };

        for (int i = 0; i < hnd->fd_count; i++) {
            if (!check_size(hnd->fds[i], hnd->alloc_sizes[i])) {
                return false;
            }
        }

        return check_size(hnd->get_share_attr_fd(), hnd->attr_size);
    }

    int map_locked(buffer_handle_t handle) REQUIRES(lock) {
        private_handle_t *hnd = (private_handle_t *)handle;
        auto it = buffer_map.find(hnd);

        if (it == buffer_map.end()) {
            MALI_GRALLOC_LOGE("BUG: Map called without importing buffer");
            return -EINVAL;
        }

        auto &data = *(it->second.get());
        if (data.ref_count == 0) {
            MALI_GRALLOC_LOGE("BUG: Found an imported buffer with ref count 0, expect errors");
        }

        if (data.bases[0] != nullptr) {
            return 0;
        }

        if (!dmabuf_sanity_check(hnd)) {
            return -EINVAL;
        }

        int error = mali_gralloc_ion_map(hnd);
        if (error != 0) {
            return error;
        }

        for (auto i = 0; i < MAX_PLANES; i++) {
            data.bases[i] = reinterpret_cast<void *>(hnd->bases[i]);
            data.alloc_sizes[i] = hnd->alloc_sizes[i];
        }

        return 0;
    }

    int validate_locked(buffer_handle_t handle) REQUIRES(lock) {
        if (private_handle_t::validate(handle) < 0) {
            MALI_GRALLOC_LOGE("Reference invalid buffer %p, returning error", handle);
            return -EINVAL;
        }

        const auto *hnd = (private_handle_t *)handle;
        if (hnd->fd_count < 1 || hnd->fd_count > MAX_PLANES || hnd->numFds != hnd->fd_count + 1) {
            return -EINVAL;
        }
        auto it = buffer_map.find(hnd);
        if (it == buffer_map.end()) {
            MALI_GRALLOC_LOGE("Reference unimported buffer %p, returning error", handle);
            return -EINVAL;
        }

        auto &data = *(it->second.get());
        if (data.fd_count != hnd->fd_count) {
            MALI_GRALLOC_LOGE("Validation failed: Buffer fd count changed after import");
            return -EINVAL;
        }
        if (data.bases[0] != nullptr) {
            for (auto i = 0; i < MAX_PLANES; i++) {
                if (data.bases[i] != reinterpret_cast<void *>(hnd->bases[i]) ||
                    data.alloc_sizes[i] != hnd->alloc_sizes[i]) {
                    MALI_GRALLOC_LOGE(
                            "Validation failed: Buffer attributes inconsistent with mapper");
                    return -EINVAL;
                }
            }
        } else {
            for (auto i = 0; i < MAX_PLANES; i++) {
                if (hnd->bases[i] != 0 || data.bases[i] != nullptr) {
                    MALI_GRALLOC_LOGE("Validation failed: Expected nullptr for unmapped buffer");
                    return -EINVAL;
                }
            }
        }

        return 0;
    }

public:
    int buffer_lock_retain(buffer_handle_t buf) EXCLUDES(lock) {
        std::lock_guard<std::mutex> _l(lock);
        private_handle_t *hnd =
                reinterpret_cast<private_handle_t *>(const_cast<native_handle *>(buf));
        auto it = buffer_map.find(hnd);
        if (it == buffer_map.end()) return -EINVAL;
        it->second->locked_ref_count++;
        return 0;
    }

    int buffer_lock_release(buffer_handle_t buf) EXCLUDES(lock) {
        std::lock_guard<std::mutex> _l(lock);
        private_handle_t *hnd =
                reinterpret_cast<private_handle_t *>(const_cast<native_handle *>(buf));
        auto it = buffer_map.find(hnd);
        if (it == buffer_map.end()) return -EINVAL;
        if (it->second->locked_ref_count == 0) return -EINVAL;

        it->second->locked_ref_count--;
        return 0;
    }
    static BufferManager &getInstance() {
        [[clang::no_destroy]] static BufferManager instance;
        return instance;
    }

    int retain(buffer_handle_t handle) EXCLUDES(lock) {
        if (private_handle_t::validate(handle) < 0) {
            MALI_GRALLOC_LOGE("Registering/Retaining invalid buffer %p, returning error", handle);
            return -EINVAL;
        }
        std::lock_guard<std::mutex> _l(lock);

        private_handle_t *hnd = (private_handle_t *)handle;
        if (hnd->fd_count < 1 || hnd->fd_count > MAX_PLANES || hnd->numFds != hnd->fd_count + 1) {
            return -EINVAL;
        }

        auto it = buffer_map.find(hnd);
        if (it == buffer_map.end()) {
            bool success = false;
            auto _data = std::make_unique<MappedData>();
            _data->fd_count = hnd->fd_count;

            std::tie(it, success) = buffer_map.insert({hnd, std::move(_data)});
            if (!success) {
                MALI_GRALLOC_LOGE("Failed to create buffer data mapping");
                return -EINVAL;
            }

            for (int i = 0; i < MAX_PLANES; i++) {
                hnd->bases[i] = 0;
            }
            hnd->attr_base = nullptr;
            memset(hnd->ion_handles, 0, sizeof(hnd->ion_handles));
        } else if (it->second->ref_count == 0) {
            MALI_GRALLOC_LOGE("BUG: Import counter of an imported buffer is 0, expect errors");
        }
        auto &data = *(it->second.get());

        data.ref_count++;
        const int error = map_locked(handle);
        if (error != 0) {
            if (--data.ref_count == 0) buffer_map.erase(it);
            return error;
        }
        if (data.ref_count == 1) {
            import_exynos_ion_handles(hnd);
            hnd->remote_pid = getpid();
        }
        return 0;
    }

    int release(buffer_handle_t handle) EXCLUDES(lock) {
        std::lock_guard<std::mutex> _l(lock);

        // Always call locked variant of validate from this function. On calling
        // the other validate variant, an attacker might launch a timing attack
        // where they would try to time their attack between the return of
        // validate and before taking the lock in this function again.
        auto error = validate_locked(handle);
        if (error != 0) {
            return error;
        }

        private_handle_t *hnd = (private_handle_t *)handle;
        auto it = buffer_map.find(hnd);
        if (it == buffer_map.end()) {
            MALI_GRALLOC_LOGE("Trying to release a non-imported buffer");
            return -EINVAL;
        }

        auto &data = *(it->second.get());
        if (data.ref_count == 0) {
            MALI_GRALLOC_LOGE("BUG: Reference held for buffer whose counter is 0");
            return -EINVAL;
        }

        data.ref_count--;
        if (data.ref_count == 0) {
            if (data.bases[0] != nullptr) {
                mali_gralloc_ion_unmap(hnd);
            }

            free_exynos_ion_handles(hnd);
            hnd->remote_pid = -1;

            /* TODO: Make this unmapping of shared meta fd into a function? */
            if (hnd->attr_base) {
                munmap(hnd->attr_base, hnd->attr_size);
                hnd->attr_base = nullptr;
            }
            buffer_map.erase(it);
        }

        return 0;
    }

    int validate(buffer_handle_t handle) EXCLUDES(lock) {
        std::lock_guard<std::mutex> _l(lock);
        return validate_locked(handle);
    }
};

int mali_gralloc_reference_retain(buffer_handle_t handle) {
    return BufferManager::getInstance().retain(handle);
}

int mali_gralloc_reference_release(buffer_handle_t handle) {
    return BufferManager::getInstance().release(handle);
}

int mali_gralloc_reference_validate(buffer_handle_t handle) {
    return BufferManager::getInstance().validate(handle);
}

int mali_gralloc_reference_lock_retain(buffer_handle_t handle) {
    return BufferManager::getInstance().buffer_lock_retain(handle);
}

int mali_gralloc_reference_lock_release(buffer_handle_t handle) {
    return BufferManager::getInstance().buffer_lock_release(handle);
}
