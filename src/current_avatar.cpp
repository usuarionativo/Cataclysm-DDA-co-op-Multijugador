#include <algorithm>
#include <iterator>
#include <memory>
#include <vector>

#include "current_avatar.h"
#include "game.h"

// Whether `who` is the avatar that some live swap_avatar of `owner` will
// restore when it ends (the `previous` of a swap that has not ended yet).
// game::remove_avatar() uses it so it never destroys an avatar that a nested
// swap would later put back into current_avatar (Task 1 review, Important #1).
// Deliberately NOT declared in current_avatar.h: header edits are batched for
// the second header pass (stage-1 gate, Ruling 4), so game.cpp repeats this
// exact declaration locally. Move it to current_avatar.h in that pass.
bool avatar_restored_by_live_swap( const current_avatar &owner, const avatar &who );

namespace
{

// One entry per swap_avatar alive, in construction order. Bookkeeping only:
// what the accessors return is still current_avatar::current. Not thread
// safe, like current_avatar and `g` themselves (one thread runs the game).
struct live_swap {
    const swap_avatar *swap;
    const current_avatar *owner;
    const avatar *previous;
};

std::vector<live_swap> &live_swaps()
{
    static std::vector<live_swap> swaps;
    return swaps;
}

} // namespace

bool avatar_restored_by_live_swap( const current_avatar &owner, const avatar &who )
{
    const std::vector<live_swap> &swaps = live_swaps();
    return std::any_of( swaps.begin(), swaps.end(), [&owner, &who]( const live_swap & s ) {
        return s.owner == &owner && s.previous == &who;
    } );
}

avatar &current_avatar::get_avatar()
{
    return *current;
}

swap_avatar::swap_avatar( avatar &new_avatar ) :
    owner( &g->current_avatar ),
    previous( owner->current )
{
    // Registered before the switch: if push_back throws, nothing changed.
    live_swaps().push_back( live_swap{ this, owner, previous } );
    owner->set( &new_avatar );
}

swap_avatar::~swap_avatar()
{
    owner->set( previous );
    // Erase this swap's own entry (normally the last one: swaps nest LIFO).
    std::vector<live_swap> &swaps = live_swaps();
    const auto it = std::find_if( swaps.rbegin(), swaps.rend(), [this]( const live_swap & s ) {
        return s.swap == this;
    } );
    if( it != swaps.rend() ) {
        swaps.erase( std::next( it ).base() );
    }
}
