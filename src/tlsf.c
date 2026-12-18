#include <stdlib.h>
#include <stddef.h>
#include <sys/mman.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <stdbool.h>
#include "tlsf.h"

/* fl = floor(log2(size)), so 1MiB (2^20) needs at least 21 rows. */
#define FL_SIZE 32
#define SL_SIZE 4
#define POOL_SIZE (1 << 20)

typedef union BlockHeader BlockHeader;

typedef struct FreeBlockHeader {
    uint32_t size;
    bool isFree;
    BlockHeader* prev;
    BlockHeader* next;
} FreeBlockHeader;

typedef struct UserPointerHeader {
    uint32_t size;
    char padding[12];
    void* ptr;
} UserPointerHeader;

union BlockHeader {
    FreeBlockHeader free;       // To be used when block is free
    UserPointerHeader claimed;  // To be used when block is claimed
};

typedef struct BlockFooter {
    /* Block size is a multiple of 16, so the low 4 bits are 0. Bit 0 holds isFree. */
    uint32_t _size;
} BlockFooter;



typedef struct TlsfGlobal {
    char* pool;
    uint32_t poolSize;
    BlockHeader* free_grid[FL_SIZE][SL_SIZE];
    uint32_t firstLayerBitmap;
    uint32_t secondLayerBitmap[FL_SIZE];
} TlsfGlobal;

void getLayerIndicesFromBlockSize(
    uint32_t size, uint32_t* firstLayerIndex, uint32_t* secondLayerIndex);
uint64_t align(uint64_t x);
void insert_free_block(
     BlockHeader* block);
BlockHeader* findLargeEnoughFreeBlock(
    
    uint32_t size, uint32_t* found_fl, uint32_t* found_sl);
void popBlockHeaderNode( uint32_t fl, uint32_t sl, BlockHeader* node);
bool isHeaderInPoolRange(BlockHeader* pBlockHeader);

TlsfGlobal tlsf;

int tlsf_init(void)
{
    assert(POOL_SIZE > sizeof(BlockHeader) + sizeof(BlockFooter));

    if (NULL != tlsf.pool && MAP_FAILED != (void *)tlsf.pool)
    {
        munmap(tlsf.pool, tlsf.poolSize);
    }
    memset(&tlsf, 0, sizeof(tlsf));

    void *pool = mmap(NULL, POOL_SIZE,
                    PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS,
                    -1, 0);

    if (MAP_FAILED == pool)
    {
        return -1;
    }

    tlsf.pool = pool;
    tlsf.poolSize = POOL_SIZE;
    memset(tlsf.free_grid, 0, sizeof(tlsf.free_grid));

    BlockHeader *pPoolHeader = pool;
    pPoolHeader->free.size = POOL_SIZE;
    pPoolHeader->free.next = NULL;
    pPoolHeader->free.prev = NULL;
    pPoolHeader->free.isFree = true;
    insert_free_block(pPoolHeader);
    return 0;
}

void getLayerIndicesFromBlockSize(
    uint32_t size, uint32_t* firstLayerIndex, uint32_t* secondLayerIndex)
{
    /* size 0 has no log; treat as the smallest bucket */
    if (0 == size)
    {
        *firstLayerIndex = 0;
        *secondLayerIndex = 0;
        return;
    }

    /* first layer: floor(log2(size)).
       size in [2^fl, 2^{fl+1}), e.g. 50 -> fl 5 -> row [32, 64). */
    uint32_t fl = 0;
    uint32_t sz = size;
    while (sz > 1)
    {
        sz >>= 1;
        fl++;
    }

    /* second layer: split [2^fl, 2^{fl+1}) into SL_SIZE equal bands.
       sl = how far we are into that range, scaled to 0 .. SL_SIZE-1. */
    uint32_t range_start = 1u << fl;
    uint32_t sl = (uint32_t)(((uint64_t)(size - range_start) * SL_SIZE) >> fl);

    *firstLayerIndex = fl;
    *secondLayerIndex = sl;
}

uint64_t align(uint64_t x)
{
    return (x + 15) & ~15;
}

static BlockFooter* footerFromHeader(BlockHeader* header)
{
    return (BlockFooter*)((char*)header + header->free.size - sizeof(BlockFooter));
}

static uint32_t footerSize(const BlockFooter* footer)
{
    return footer->_size & ~1u;
}

static bool footerIsFree(const BlockFooter* footer)
{
    return 0 != (footer->_size & 1u);
}

static void writeBlockFooter(BlockFooter* footer, BlockHeader* header)
{
    footer->_size = header->free.size | (header->free.isFree ? 1u : 0u);
}

static bool isFooterInPoolRange(BlockFooter* pFooter)
{
    return (char*)tlsf.pool <= (char*)pFooter
    && (char*)(pFooter + 1) <= (char*)tlsf.pool + tlsf.poolSize;
}

void insert_free_block(BlockHeader* block)
{
    uint32_t fl = 0, sl = 0;
    getLayerIndicesFromBlockSize(block->free.size, &fl, &sl);
    block->free.prev = NULL;
    block->free.next = tlsf.free_grid[fl][sl];
    if (NULL != tlsf.free_grid[fl][sl])
    {
        tlsf.free_grid[fl][sl]->free.prev = block;
    }
    tlsf.free_grid[fl][sl] = block;

    block->free.isFree = true;

    // update bitmaps
    tlsf.firstLayerBitmap |= 1u << fl;
    tlsf.secondLayerBitmap[fl] |= 1u << sl;

    writeBlockFooter(footerFromHeader(block), block);
}

/* Return smallest size a block in free_grid[fl][sl] can have */
static uint32_t bandLowerBound(uint32_t fl, uint32_t sl)
{
    uint32_t range_start = 1u << fl;
    uint32_t band_width = range_start / SL_SIZE;
    return range_start + sl * band_width;
}

/* 
Find first free block of the first safe band

A safe band is a band for block sizes [low, high) where 
<size> <= low. This means any block in that band can accomodate our
desired size. 

Also get the grid index of this band.

E.g. if size=50 and bands are 46-49, 48-51, 52-55,
the 48-51 band fits 50 but 52-55 blocks are guaranteed to fit 50.
Also must actually have free blocks in that band

Returns NULL if no such free block exists. 
*/
BlockHeader* findLargeEnoughFreeBlock(
    uint32_t size, uint32_t* found_fl, uint32_t* found_sl)
{
    uint32_t fl = 0, sl = 0;
    getLayerIndicesFromBlockSize(size, &fl, &sl);

    /* 
    Find first safe band (uses nested for loop but is at most 2
    iterations)
    */

    // If (fl, sl) is not a safe band, start at immediate next band
    if (bandLowerBound(fl, sl) < size)  
    {
        if (sl < SL_SIZE - 1)   // More bands in this FL row 
        {
            sl++;
        }
        else
        {
            if (fl < FL_SIZE - 1)   // More FL rows
            {
                fl++;
                sl = 0;
            }
            else    // Reached the biggest band and still can't fit
            {
                return NULL;
            }
        }
    }

    /* Check if the safe band's row has a free block, starting
    at the free band
    */
    for (uint32_t i = sl; i < SL_SIZE; i++)
    {
        if (NULL != tlsf.free_grid[fl][i])
        {
            *found_fl = fl;
            *found_sl = i;
            return tlsf.free_grid[fl][i];
        }
    }

    /* Safe band row doesn't have free block. 
    Do bitmap search to find next row with a free block */
    uint32_t flMask = (~((1u << fl) - 1)) << 1; // only bits after fl-th bit 
    uint32_t firstLayerBitmapMasked = tlsf.firstLayerBitmap & flMask;    
    if (0 == firstLayerBitmapMasked)    // Nothing free
    {
        return NULL;
    }
    uint32_t availableFl = __builtin_ctz(firstLayerBitmapMasked);   // First FL row with free block
    uint32_t availableSl = __builtin_ctz(tlsf.secondLayerBitmap[availableFl]);
    
    *found_fl = availableFl;
    *found_sl = availableSl;
    return tlsf.free_grid[availableFl][availableSl];
}

void* tlsf_malloc(uint32_t n)
{
    /* n payload bytes, plus the bytes before claimed.ptr, plus the footer */
    uint32_t need = (uint32_t)align(n + offsetof(UserPointerHeader, ptr) + sizeof(BlockFooter));

    /* First band whose every block is >= need */
    uint32_t found_fl = 0, found_sl = 0;
    /* Get first free block */
    BlockHeader* pClaimedHeader = findLargeEnoughFreeBlock(
        need, &found_fl, &found_sl);
    BlockFooter* pClaimedFooter;
    if (NULL == pClaimedHeader)  
    {
        return NULL;
    }

    /* Pop this free block */
    popBlockHeaderNode(found_fl, found_sl, pClaimedHeader);

    /* Split: 
    We claim <need> bytes from the free block. Is the leftover large
    enough to file as a new free block? 

    If so, our claimed free block will only take <need> bytes, and file the leftover as a new block

    Otherwise, our claimed free block will keep its entire original size, with no leftover (leftover would be too small anyway) 
    */
    if (pClaimedHeader->free.size - need >= sizeof(BlockHeader) + sizeof(BlockFooter))
    {
        /* Start leftover past the <need> bytes we kept */
        BlockHeader* pTailHeader = (BlockHeader*)((char*)pClaimedHeader + need);

        pClaimedFooter = (BlockFooter*)pTailHeader - 1;

        // Populate info of new tail
        pTailHeader->free.size = pClaimedHeader->free.size - need;
        pTailHeader->free.prev = NULL;
        pTailHeader->free.next = NULL;
        pTailHeader->free.isFree = true;
        pClaimedHeader->free.size = need;    // update our size

        // Register the new tail
        insert_free_block(pTailHeader);
    }
    else
    {
        pClaimedFooter = footerFromHeader(pClaimedHeader);
    }

    writeBlockFooter(pClaimedFooter, pClaimedHeader);
        

    /* User pointer is claimed.ptr, inside the header. */
    return &pClaimedHeader->claimed.ptr;
}

void* tlsf_realloc(void *ptr, uint32_t newSize)
{
    /* ptr is claimed.ptr, inside the header. */
    BlockHeader* pCurrHeader = (BlockHeader*)((char*)ptr - offsetof(UserPointerHeader, ptr));
    uint32_t need = (uint32_t)align(newSize + offsetof(UserPointerHeader, ptr) + sizeof(BlockFooter));

    if (need == pCurrHeader->free.size)   // No resize, do nothing
    {
        return ptr;
    }

    BlockFooter* pCurrFooter = footerFromHeader(pCurrHeader);

    /* Is this a shrinking resize? */
    if (need < pCurrHeader->free.size)
    {
        /* 
        Break current block into two: kept block (newSize)
        and a tail block */

        // Is the leftover tail block big enough to be a new block?
        if (pCurrHeader->free.size - need >= sizeof(BlockHeader) + sizeof(BlockFooter))
        {
            // Set up tail block
            BlockHeader* pTailHeader = (BlockHeader*)((char*)pCurrHeader + need);
            pTailHeader->free.size = pCurrHeader->free.size - need;
            pTailHeader->free.prev = NULL;
            pTailHeader->free.next = NULL;
            pTailHeader->free.isFree = true;
            writeBlockFooter(footerFromHeader(pTailHeader), pTailHeader);

            // Update current block. Its footer is immediately before the tail.
            pCurrHeader->free.size = need;
            writeBlockFooter((BlockFooter*)pTailHeader - 1, pCurrHeader);
        
            /* Tail's user pointer is its claimed.ptr, not the byte after the header. */
            tlsf_free(&pTailHeader->claimed.ptr);
        }
        else
        {
            // do nothing
        }
    } 
    else    // Enlargening resize 
    {
        /* Check if we can simply carve out of right neighbour 
        (right neighbour leftover becomes 'tail')
        */
        /* Right header begins immediately after this block's footer. */
        BlockHeader* pRightHeader = (BlockHeader*)(pCurrFooter + 1);
        if (true == isHeaderInPoolRange(pRightHeader) 
            && true == pRightHeader->free.isFree
            && need <= pCurrHeader->free.size + pRightHeader->free.size)
        {
            uint32_t leftover = pCurrHeader->free.size + pRightHeader->free.size - need;
            // Move right free neighbour to possibly new free grid position
            uint32_t fl, sl;
            getLayerIndicesFromBlockSize(pRightHeader->free.size, &fl, &sl);
            popBlockHeaderNode(fl, sl, pRightHeader);
            BlockFooter* pRightFooter = footerFromHeader(pRightHeader);

            // We can carve out of right, but keep it as a free block
            if (leftover >= sizeof(BlockHeader) + sizeof(BlockFooter))
            {
                // Change right neighbour (becomes 'tail'), now that we've carved it
                BlockHeader* pNewRightHeader = (BlockHeader*)((char*)pCurrHeader + need);
                pNewRightHeader->free.size = leftover;
                insert_free_block(pNewRightHeader);

                // Update current block. Its footer is immediately before the new right header.
                pCurrHeader->free.size = need;
                writeBlockFooter((BlockFooter*)pNewRightHeader - 1, pCurrHeader);
            
            }
            else    // Carve would leave right neighbour too small. Merge with right neighbour completely
            {
                pCurrHeader->free.size = pCurrHeader->free.size + pRightHeader->free.size;
                writeBlockFooter(pRightFooter, pCurrHeader);
            }
        }
        else
        {
            /* Run tlsf_malloc(newSize), copy bytes, and free this block */
            char* pNewlyClaimedSpace = tlsf_malloc(newSize);
            if (NULL == pNewlyClaimedSpace)
            {
                return NULL;
            }

            /* Copy the old payload, from claimed.ptr up to the footer. */
            memcpy(pNewlyClaimedSpace, &pCurrHeader->claimed.ptr,
                pCurrHeader->free.size - offsetof(UserPointerHeader, ptr) - sizeof(BlockFooter));

            /* Old block's user pointer is its claimed.ptr. */
            tlsf_free(&pCurrHeader->claimed.ptr);

            return pNewlyClaimedSpace;
        }
    }

    return ptr;
}

void tlsf_free(void *ptr)
{
    if (NULL == ptr)
    {
        return;
    }

    /* ptr is claimed.ptr, inside the header. */
    BlockHeader* pCurrHeader = (BlockHeader*)((char *)ptr - offsetof(UserPointerHeader, ptr));
    BlockFooter* pCurrFooter = footerFromHeader(pCurrHeader);
    /* 
    If left or right are free, we should merge 
    into a new, combined free block.
    Initialize new block assuming it's only the current block
    */
    BlockHeader* pNewHeader = pCurrHeader;
    uint32_t newSize = pCurrHeader->free.size;

    /* Left footer is the BlockFooter immediately before this header. */
    BlockFooter* pLeftFooter = (BlockFooter*)pCurrHeader - 1;
    if (true == isFooterInPoolRange(pLeftFooter)
        && true == footerIsFree(pLeftFooter))
    {
        BlockHeader* pLeftHeader = (BlockHeader*)((char*)pCurrHeader - footerSize(pLeftFooter));
        assert(true == isHeaderInPoolRange(pLeftHeader));

        uint32_t fl, sl;
        getLayerIndicesFromBlockSize(pLeftHeader->free.size, &fl, &sl);
        popBlockHeaderNode(fl, sl, pLeftHeader);

        pNewHeader = pLeftHeader;
        newSize += pLeftHeader->free.size;
    }

    /* Right header begins immediately after this block's footer. */
    BlockHeader* pRightHeader = (BlockHeader*)(pCurrFooter + 1);

    if (true == isHeaderInPoolRange(pRightHeader)
        && true == pRightHeader->free.isFree)
    {
        BlockFooter* pRightFooter = footerFromHeader(pRightHeader);
        assert(true == isFooterInPoolRange(pRightFooter));

        uint32_t fl, sl;
        getLayerIndicesFromBlockSize(pRightHeader->free.size, &fl, &sl);
        popBlockHeaderNode(fl, sl, pRightHeader);

        newSize += footerSize(pRightFooter);
    }

    /* Update new block info */
    pNewHeader->free.size = newSize;
    pNewHeader->free.isFree = true;
    pNewHeader->free.prev = NULL;
    pNewHeader->free.next = NULL;

    insert_free_block(pNewHeader);
}

/* 
Pop <node> from the linked list at free_grid[fl][sl]

Assumes <node> is an element of the list
*/
void popBlockHeaderNode( uint32_t fl, uint32_t sl, BlockHeader* node)
{
    node->free.isFree = false;

    /* Is this node the head? */
    if (NULL == node->free.prev)
    {
        tlsf.free_grid[fl][sl] = node->free.next;
        
        if (NULL != node->free.next)
        {
            node->free.next->free.prev = NULL;
        }
        else // Grid is empty now
        {
            // Update bitmaps
            tlsf.secondLayerBitmap[fl] &= ~(1u << sl);
            if (0 == tlsf.secondLayerBitmap[fl])
            {
                tlsf.firstLayerBitmap &= ~(1u << fl);
            }
        }
        
        node->free.next = NULL;
        return;
    }

    /* a - node - b becomes a - b */
    node->free.prev->free.next = node->free.next;

    /* Is this node not the tail? */
    if (NULL != node->free.next)
    {
        node->free.next->free.prev = node->free.prev;
    }

    return;
}

bool isHeaderInPoolRange(BlockHeader* pBlockHeader)
{
    return (char*)tlsf.pool <= (char*)pBlockHeader 
    && (char*)(pBlockHeader + 1) <= (char*)tlsf.pool + tlsf.poolSize; 
}
