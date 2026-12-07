
#include <cassert>
#include <cstdint>
#include <cstring>

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;

/*
     INSERTION DIAGRAM:
     J = kTimerWheelSize - 1
     N = kMaxSessions - 1

     size == 0
     Memory View:
     sessions = [(Empty Session 0), ...., (Empty Session N)]
     nodes = [0, ...., N, Sentinel_0, ....., Sentinel_J]
      bump_ptr^

     Linked List View in bucket i
     Sentinel_i
            |------------|
     /----->| Sentinel 2 | 
     \------- next       | <------\
            |       prev ---------/
            |------------|


     size == 1, insert Node A with TTL=2
     Memory View
     sessions = [(Node A Session), (Empty Session 1), ...., (Empty Session N)]
     nodes = [0, 1, ....., N, ....]
         bump_ptr^
    
     Linked List View in Bucket=2

     previous index (is Sentinel_2)
     /--------------------------------------------|
     |      |------------|                 |------V-----|
     |      | Sentinel 2 |                 |   Node A   | 
     \------- next       |<----------------- next       |
            |       prev ----------------->|       prev ---\
            |------------|                 |------------|   |
                      ^------------------------------------/



     size == 2, insert Node B with TTL=2 (tick still same)
     Memory View
     sessions = [(Node A Session), (Node B Session), ...., (Empty Session N)]
     nodes = [0, 1, 2, ...., N, ....]
            bump_ptr^

     previous index (is Node A)
     /------------------------------------------------------------------------V
     |      |------------|                 |------------|                 |------------|
     |      | Sentinel 2 |                 |   Node A   |                 |   Node B   |
     \------- next       |<----------------- next       |<----------------- next       |
            |       prev ----------------->|       prev ----------------->|       prev ---\
            |------------|                 |------------|                 |------------|   |
                 ^------------------------------------------------------------------------/ 


     FREEING A SESSION

     size == 1, Remove Node A, then Node B
     Memory View
     sessions = [(Node A Session), (Node B Session), ...., (Empty Session N)]
     nodes = [0, 1, 2, ...., N, ....]
            bump_ptr^

     /--------------------------------------------|
     |      |------------|                 |------V-----|
     |      | Sentinel 2 |                 |   Node B   | 
     \------- next       |<----------------- next       |
            |       prev ----------------->|       prev ---\
            |------------|                 |------------|   |
                      ^------------------------------------/

     Free-list-head
            |------------|                 |------------|
            |            |                 |   Node A   | 
            |  INVALID   |<----------------- next       |<------ free_list_head
            |            |                 |      prev  ---> ??
            |------------|                 |------------|


     size == 0, Remove Node A, then Node B
     Memory View
     sessions = [(Node A Session), (Node B Session), ...., (Empty Session N)]
     nodes = [0, 1, 2, ...., N, ....]
            bump_ptr^

            |------------|
     /----->| Sentinel 2 | 
     \------- next       | <------\
            |       prev ---------/
            |------------|

     Free-list-head
            |------------|            |------------|             |------------|
            |            |            |   Node A   |             |   Node B   |
            |  INVALID   |<------------ next       |<------------- next       |<------ free_list_head
            |            |            |      prev  ---> ??       |      prev  ---> ??
            |------------|            |------------|             |------------|
*/

struct Session
{
};

template <u32 kMaxSessions, u32 kMaxTtl>
class SessionAllocator
{
    static constexpr u32 kTimerWheelSize = kMaxTtl;
    static constexpr u32 INVALID = UINT32_MAX;

    struct Node
    {
        u32 prev;
        u32 next;

        u32 counter;
        u32 expires_at_tick;
    };

    // Session data
    // This could be stored with the Node struct
    // Will have to benchmark memory metrics to find out
    Session sessions[kMaxSessions];

    // Structure to allocate sessions from
    Node nodes[kMaxSessions + kTimerWheelSize];

    u32 bump_ptr = 0;
    u32 free_list_head = INVALID;
    u32 active_session_count = 0;
    u32 incrementer = 0;

    // corresponds to seconds
    u32 monotonic_tick = 0;

    u32 active_session_counts[kTimerWheelSize];

public:

    SessionAllocator()
    {
        memset(active_session_counts, 0, sizeof(active_session_counts));
        for (u32 i = 0; i < kTimerWheelSize; ++i)
        {
            nodes[kMaxSessions + i].next = kMaxSessions + i;
            nodes[kMaxSessions + i].prev = kMaxSessions + i;
        }
    }

    u32 allocate(Session &&s, u32 ttl)
    {
        if (ttl > kMaxTtl) ttl = kMaxTtl;
        if (ttl == 0) ttl = 1;

        u32 idx;
        if (free_list_head != INVALID)
        {
            idx = free_list_head;
            free_list_head = nodes[idx].next;
        }
        else if (bump_ptr < kMaxSessions)
        {
            idx = bump_ptr++;
        }
        else
        {
            return INVALID;
        }

        const u32 bucket_idx = (monotonic_tick + ttl) % kTimerWheelSize;
        const u32 sentinel_idx = kMaxSessions + bucket_idx;

        nodes[idx].counter++;
        active_session_count++;
        active_session_counts[bucket_idx]++;
        nodes[idx].expires_at_tick = monotonic_tick + ttl;

        // Insert node `idx` to the front of bucket_idx's queue 
        const u32 prev_idx = nodes[sentinel_idx].prev;
        nodes[idx].prev = sentinel_idx;
        nodes[idx].next = prev_idx;
        nodes[prev_idx].prev = idx;
        nodes[sentinel_idx].next = idx;
        return idx;
    }

    // possibly needed for autn (resync if we decide to extend a session's time)
    void refresh_ttl(u32 idx, u32 new_ttl)
    {
        if (new_ttl == 0) new_ttl = 1;
        if (new_ttl > kMaxTtl) new_ttl = kMaxTtl;

        // Unlink node `idx` (Look at Diagram to help understand)
        nodes[nodes[idx].next].prev = nodes[idx].prev;
        nodes[nodes[idx].prev].next = nodes[idx].next;
        active_session_counts[nodes[idx].expires_at_tick % kMaxTtl]--;

        const u32 bucket_idx = (monotonic_tick + new_ttl) % kTimerWheelSize;
        const u32 sentinel_idx = kMaxSessions + bucket_idx;

        nodes[idx].expires_at_tick = monotonic_tick + new_ttl;

        // Insert node `idx` to the front of bucket_idx's queue 
        const u32 prev_idx = nodes[sentinel_idx].prev;
        nodes[idx].prev = sentinel_idx;
        nodes[idx].next = prev_idx;
        nodes[prev_idx].prev = idx;
        nodes[sentinel_idx].next = idx;
    }

    // when we call free_session() instead of it being reaped
    void free(u32 idx)
    {
        assert(active_session_count > 0);
        assert(active_session_counts[nodes[idx].bucket_idx] > 0);

        // Unlink node by joining its prev and next
        nodes[nodes[idx].next].prev = nodes[idx].prev;
        nodes[nodes[idx].prev].next = nodes[idx].next;
    
        // invalidate it
        nodes[idx].expires_at_tick = monotonic_tick;

        // add to free list
        nodes[idx].next = free_list_head;
        free_list_head = idx;

        active_session_counts[nodes[idx].bucket_idx]--;
        active_session_count--;
    }

    // if nodes don't have a trivial destruction
    template <typename F>
    void expire_non_trivial(F &&on_expire)
    {
        monotonic_tick++;
        const u32 bucket_idx = monotonic_tick % kMaxTtl;
        const u32 sentinel_idx = kMaxSessions + bucket_idx;
        u32 cur_idx = nodes[sentinel_idx].next;

        while (cur_idx != sentinel_idx)
        {
            assert(active_session_count > 0);
            assert(active_session_counts[bucket_idx] > 0);

            on_expire(sessions + cur_idx);

            nodes[cur_idx].next = free_list_head;
            free_list_head = cur_idx;

            active_session_counts[bucket_idx]--;
            active_session_count--;

            cur_idx = nodes[cur_idx].next;
        }

        nodes[sentinel_idx].next = sentinel_idx;
        nodes[sentinel_idx].prev = sentinel_idx;
    }

    // nodes have a trivial destruction
    void expire_trivial()
    {
        monotonic_tick++;
        const u32 bucket_idx = monotonic_tick % kMaxTtl;
        const u32 sentinel_idx = kMaxSessions + bucket_idx;
        u32 head_idx = nodes[sentinel_idx].prev;

        if (head_idx != sentinel_idx)
        {
            assert(active_session_count > 0);
            assert(active_session_counts[bucket_idx] > 0);

            nodes[head_idx].next = free_list_head;
            free_list_head = nodes[sentinel_idx].next;

            nodes[sentinel_idx].next = sentinel_idx;
            nodes[sentinel_idx].prev = sentinel_idx;

            active_session_count -= active_session_counts[bucket_idx];
            active_session_counts[bucket_idx] = 0;
        }
    }

    bool is_active(u32 idx, u32 expected_counter)
    {
        return idx < bump_ptr &&
               nodes[idx].counter == expected_counter &&
               nodes[idx].expires_at_tick > monotonic_tick;
    }
};
