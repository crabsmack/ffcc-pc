#ifndef _FFCC_MAIN_H_
#define _FFCC_MAIN_H_

#if TARGET_PC
void ffcc_game_main(int, char**);   // the game's main; the exe's is port/main.cpp
#else
void main(int, char**);
#endif

#endif // _FFCC_MAIN_H_
