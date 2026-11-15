#pragma once
#ifndef CATA_SRC_CURRENT_AVATAR_H
#define CATA_SRC_CURRENT_AVATAR_H

class avatar;

// The purpose of this class is to contain a reference to the current avatar,
// i.e. the one that get_avatar(), get_player_character() and get_player_view()
// return. This is normally the primary avatar (game::u), but differs while a
// swap_avatar is alive (the co-op server processing a second avatar). Mirror of
// current_map. Its only intended use is to be kept by the game object; every
// game instance points its own current_avatar at its own u in its constructor.
class current_avatar
{
        friend class game;
        friend class swap_avatar;

    protected:
        void set( avatar *new_avatar ) {
            current = new_avatar;
        }

    public:
        avatar &get_avatar();
    protected:
        avatar *current = nullptr;
};

// The purpose of this class is to swap out the current avatar for the duration
// of this object's lifetime (RAII): the destructor restores the previous one,
// also when the scope is left by an exception. Swaps nest, and swapping to the
// avatar that is already current is a no-op. Mirror of swap_map.
//
// IMPORTANT: this changes ONLY what the three accessors (get_avatar(),
// get_player_character(), get_player_view()) return. It does NOT change the
// member game::u: the code inside game (game.cpp, do_turn.cpp, game_io.cpp,
// handle_action.cpp...) uses u directly and keeps referring to the PRIMARY
// avatar while a swap_avatar is alive.
//
// The previous avatar is restored into the current_avatar of the game that was
// `g` when the swap began, even if `g` points to another game instance (another
// server zone) when the swap ends.
class swap_avatar
{
    public:
        explicit swap_avatar( avatar &new_avatar );
        ~swap_avatar();

        swap_avatar( const swap_avatar & ) = delete;
        swap_avatar &operator=( const swap_avatar & ) = delete;

    private:
        current_avatar *owner;
        avatar *previous;
};

#endif // CATA_SRC_CURRENT_AVATAR_H
