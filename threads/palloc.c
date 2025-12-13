#include "threads/palloc.h"
#include <bitmap.h>
#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "threads/loader.h"
#include "threads/synch.h"
#include "threads/vaddr.h"

/* Page allocator.  Hands out memory in page-size (or
   page-multiple) chunks.  See malloc.h for an allocator that
   hands out smaller chunks.

   System memory is divided into two "pools" called the kernel
   and user pools.  The user pool is for user (virtual) memory
   pages, the kernel pool for everything else.  The idea here is
   that the kernel needs to have memory for its own operations
   even if user processes are swapping like mad.

   By default, half of system RAM is given to the kernel pool and
   half to the user pool.  That should be huge overkill for the
   kernel pool, but that's just fine for demonstration purposes. */

/* A memory pool. */
struct pool
{
    struct lock lock;        /* Mutual exclusion. */
    struct bitmap *used_map; /* Bitmap of free pages. */
    uint8_t *base;           /* Base of pool. */

    struct list free_list[MAX_ORDER]; // 이 부분 추가함



};

/* Two pools: one for kernel data, one for user pages. */
static struct pool kernel_pool, user_pool;

static void init_pool (struct pool *, void *base, size_t page_cnt,
                       const char *name);
static bool page_from_pool (const struct pool *, void *page);

/* Initializes the page allocator.  At most USER_PAGE_LIMIT
   pages are put into the user pool. */

//이 변수의 값이 PAL_NEXT_FIT이 되면 Next fit으로 모드를 바꾼다.
static enum palloc_mode palloc_mode = PAL_FIRST_FIT;

//마지막 탐색 지점을 저장하는 변수
static size_t next_fit_last_idx = 0; //next Fit 상태 변수
void
palloc_set_mode (enum palloc_mode mode)
{
  palloc_mode = mode;
}



void
palloc_init (size_t user_page_limit)
{
    /* Free memory starts at 1 MB and runs to the end of RAM. */
    uint8_t *free_start = ptov (1024 * 1024);
    uint8_t *free_end = ptov (init_ram_pages * PGSIZE);
    size_t free_pages = (free_end - free_start) / PGSIZE;
    size_t user_pages = free_pages / 2;
    size_t kernel_pages;
    if (user_pages > user_page_limit)
        user_pages = user_page_limit;
    kernel_pages = free_pages - user_pages;

    /* Give half of memory to kernel, half to user. */
    init_pool (&kernel_pool, free_start, kernel_pages, "kernel pool");
    init_pool (&user_pool, free_start + kernel_pages * PGSIZE,
               user_pages, "user pool");
}


//================================================================
//
static int
page_cnt_to_order (size_t page_cnt)
{
    int order = 0;//2의 0승을 확인해본다.
    while ((size_t)(1 << order) < page_cnt)
        order++;//다음 승수를 찾는다.
    return order;//충분한 크기가 되면 반환한다.
}

// Buddy System 할당 부분
static size_t
buddy_alloc (struct pool *p, size_t page_cnt)
{
    int target_order = page_cnt_to_order (page_cnt);
    if (target_order >= MAX_ORDER) return BITMAP_ERROR;

    // target_order부터 위로 올라가며 빈 블록이 있는 리스트를 찾는다.
    int current_order = target_order;
    while (current_order < MAX_ORDER && list_empty (&p->free_list[current_order])) {
        current_order++; //2,4,8,16....
    }

    //다 뒤졌는데 빈 블록이 없으면 에러를 반환한다.
    if (current_order == MAX_ORDER) return BITMAP_ERROR;

    // 블록을 하나 꺼낸다.
    struct list_elem *e = list_pop_front (&p->free_list[current_order]);
    
    // 꺼낸 블록이 target_order보다 크다면 Spilt 을 해야한다.
    while (current_order > target_order) {
        current_order--;
        // 반으로 쪼갰을 때 뒷부분의 주소를 계산한다..
        void *buddy = (void *)e + (1 << current_order) * PGSIZE;
        // 뒷부분은 해당 크기의 리스트에 넣어 보관한다.
        list_push_back (&p->free_list[current_order], (struct list_elem *)buddy);
        // 한번으로 되지 않을 수도 있다.
        //더 작은 크기로 쪼개기 위해 루프를 돈다.
    }

    // 최종적으로 계산된 주소를 반환한다.
    return ((uint8_t *)e - p->base) / PGSIZE;
}

//====================================================================================


//해제하고 병합하는 코드
static void
buddy_free (struct pool *p, size_t page_idx, size_t page_cnt)
{
     bitmap_set_multiple (p->used_map, page_idx, page_cnt, false);
   //==========================================================
    int order = page_cnt_to_order (page_cnt);
    size_t current_idx = page_idx;

    // 최고 차수(MAX_ORDER - 1)에 도달할 때까지 계속 합치기를 시도한다.
    while (order < MAX_ORDER - 1) {
        // 합칠 인덱스 계산
        size_t buddy_idx = current_idx ^ (1 << order);
        
        // 버디가 비어있는 상태인지 확인한다.
        struct list_elem *e;
        bool buddy_found = false;

        for (e = list_begin (&p->free_list[order]); e != list_end (&p->free_list[order]);
             e = list_next (e)) {
            // 주소를 인덱스로 변환해서 비교한다.
            size_t temp_idx = ((uint8_t *)e - p->base) / PGSIZE;
            if (temp_idx == buddy_idx) {
                buddy_found = true;
                break;
            }
        }

        // 버디가 사용 중이라면 합칠 수 없으므로 멈춘다.
        if (!buddy_found) break;

        // 비어있다면, 리스트에서 버디를 꺼내고 병합한다.
        list_remove (e);
        // 합쳐진 블록의 시작 번호는 둘 중 작은 번호가 된다.
        current_idx = current_idx < buddy_idx ? current_idx : buddy_idx;
        order++; // 크기가 커졌으므로 다음 차수로 가서 또 합칠 게 있는지 확인한다..
    }

    // 최종적으로  나온 결과를 리스트에 넣는다.
      struct list_elem *final_block = (struct list_elem *)(p->base + current_idx * PGSIZE);
    list_push_back (&p->free_list[order], final_block);
}















/* Obtains and returns a group of PAGE_CNT contiguous free pages.
   If PAL_USER is set, the pages are obtained from the user pool,
   otherwise from the kernel pool.  If PAL_ZERO is set in FLAGS,
   then the pages are filled with zeros.  If too few pages are
   available, returns a null pointer, unless PAL_ASSERT is set in
   FLAGS, in which case the kernel panics. */
void *
palloc_get_multiple (enum palloc_flags flags, size_t page_cnt)
{
    struct pool *pool = flags & PAL_USER ? &user_pool : &kernel_pool;
    void *pages;
    size_t page_idx;

    if (page_cnt == 0)
        return NULL;

    lock_acquire (&pool->lock);

   switch (palloc_mode) {
        case PAL_FIRST_FIT:
            // 원래 핀토스 방식: First Fit
            page_idx = bitmap_scan_and_flip (pool->used_map, 0, page_cnt, false);
            break;

        case PAL_NEXT_FIT:
            // Next Fit(저장해둔 next_fit_last_idx부터 탐색)
            page_idx = bitmap_scan_next_fit_and_flip (pool->used_map, &next_fit_last_idx, page_cnt, false);
            break;

        case PAL_BEST_FIT:
          page_idx = bitmap_scan_best_fit_and_flip (pool->used_map, page_cnt, false);
          break;
        
        case PAL_BUDDY:
          page_idx = buddy_alloc(pool, page_cnt);
           if (page_idx != BITMAP_ERROR) {
              bitmap_set_multiple (pool->used_map, page_idx, page_cnt, true);
             }
          break;
      

        default:
            //  Best Fit 등.. 좀 있다 구현할 것들
            page_idx = bitmap_scan_and_flip (pool->used_map, 0, page_cnt, false);
            
            break;
    }

    //page_idx = bitmap_scan_and_flip (pool->used_map, 0, page_cnt, false);//기존에 있던 코드

   
    lock_release (&pool->lock);

    if (page_idx != BITMAP_ERROR)
        pages = pool->base + PGSIZE * page_idx;
    else
        pages = NULL;

    if (pages != NULL)
        {
            if (flags & PAL_ZERO)
                memset (pages, 0, PGSIZE * page_cnt);
        }
    else
        {
            if (flags & PAL_ASSERT)
                PANIC ("palloc_get: out of pages");
        }

    return pages;
}

/* Obtains a single free page and returns its kernel virtual
   address.
   If PAL_USER is set, the page is obtained from the user pool,
   otherwise from the kernel pool.  If PAL_ZERO is set in FLAGS,
   then the page is filled with zeros.  If no pages are
   available, returns a null pointer, unless PAL_ASSERT is set in
   FLAGS, in which case the kernel panics. */
void *
palloc_get_page (enum palloc_flags flags)
{
    return palloc_get_multiple (flags, 1);
}

/* Frees the PAGE_CNT pages starting at PAGES. */
void
palloc_free_multiple (void *pages, size_t page_cnt)
{
    struct pool *pool;
    size_t page_idx;

    ASSERT (pg_ofs (pages) == 0);
    if (pages == NULL || page_cnt == 0)
        return;

    if (page_from_pool (&kernel_pool, pages))
        pool = &kernel_pool;
    else if (page_from_pool (&user_pool, pages))
        pool = &user_pool;
    else
        NOT_REACHED ();

    page_idx = pg_no (pages) - pg_no (pool->base);

#ifndef NDEBUG
    memset (pages, 0xcc, PGSIZE * page_cnt);
#endif
   lock_acquire (&pool->lock); // 여러 스레드가 동시에 리스트를 수정하지 못하게 락을 잡는다.

   if (palloc_mode == PAL_BUDDY) {
        // 머지 함수 호
        buddy_free (pool, page_idx, page_cnt);
    }else {
        // 그게 아니면 기존 다른 모드들..First, Next, Best Fit
        // 이동시켰다
        ASSERT (bitmap_all (pool->used_map, page_idx, page_cnt));
        bitmap_set_multiple (pool->used_map, page_idx, page_cnt, false);
    }
    //ASSERT (bitmap_all (pool->used_map, page_idx, page_cnt));
    //bitmap_set_multiple (pool->used_map, page_idx, page_cnt, false);

   lock_release (&pool->lock); // 락 해제
}

/* Frees the page at PAGE. */
void
palloc_free_page (void *page)
{
    palloc_free_multiple (page, 1);
}

/* Initializes pool P as starting at START and ending at END,
   naming it NAME for debugging purposes. */
static void
init_pool (struct pool *p, void *base, size_t page_cnt, const char *name)
{
    size_t allocated_pages = 0;
    /* We'll put the pool's used_map at its base.
     Calculate the space needed for the bitmap
     and subtract it from the pool's size. */
    size_t bm_pages = DIV_ROUND_UP (bitmap_buf_size (page_cnt), PGSIZE);
    if (bm_pages > page_cnt)
        PANIC ("Not enough memory in %s for bitmap.", name);
    page_cnt -= bm_pages;

    printf ("%zu pages available in %s.\n", page_cnt, name);

    /* Initialize the pool. */
    lock_init (&p->lock);
    p->used_map = bitmap_create_in_buf (page_cnt, base, bm_pages * PGSIZE);
    p->base = base + bm_pages * PGSIZE;

   //====================================================================
   // 리스트 초기화
   for (int i = 0; i < MAX_ORDER; i++) {
        list_init (&p->free_list[i]);
    }
   while (allocated_pages < page_cnt) {
        int order = 0;
        // 남은 페이지 내에서 넣을 수 있는 가장 큰 2^order를 찾는다.
        while (order < MAX_ORDER - 1) {
            size_t block_size = 1 << (order + 1);
            if (block_size > (page_cnt - allocated_pages)) break;
            
            // 주소 정렬 확인 (주소 % 블록크기 == 0)
            // 현재 보고 잇는 메모리의 실제 주소를 계산한다(adress)
            uintptr_t address = (uintptr_t)(p->base + allocated_pages * PGSIZE);
           
           //블록의 전체 크기를 계산한다. 
           //예) order가 2라면 block_size는 4가 되며, 4*4096(PGSIZE) 바이트가 된다.
           //주소가 블록 크기로 나누어 떨어지는지 확인한다.
            if (address % (block_size * PGSIZE) != 0) break;
           //size_t block_bytes = block_size * PGSIZE;
            
            order++;
        }
        // 찾은 것을 리스트에 삽입한다.
        struct list_elem *e = (struct list_elem *)(p->base + allocated_pages * PGSIZE);
        list_push_back (&p->free_list[order], e);
        allocated_pages += (1 << order);
    }
    //====================================================================
   
}

/* Returns true if PAGE was allocated from POOL,
   false otherwise. */
static bool
page_from_pool (const struct pool *pool, void *page)
{
    size_t page_no = pg_no (page);
    size_t start_page = pg_no (pool->base);
    size_t end_page = start_page + bitmap_size (pool->used_map);

    return page_no >= start_page && page_no < end_page;
}
