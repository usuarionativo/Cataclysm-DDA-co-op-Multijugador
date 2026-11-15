#include <memory>

#include "current_avatar.h"
#include "game.h"

avatar &current_avatar::get_avatar()
{
    return *current;
}

swap_avatar::swap_avatar( avatar &new_avatar ) :
    owner( &g->current_avatar ),
    previous( owner->current )
{
    owner->set( &new_avatar );
}

swap_avatar::~swap_avatar()
{
    owner->set( previous );
}
