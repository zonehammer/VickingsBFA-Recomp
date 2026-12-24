// Viking: Battle for Asgard: the game's text without the console's own names.
//
// TEXT\<LANGUAGE>\GLOBALS.TXT is plain text, one {message} per [name], in Windows-1252. A
// message is replaced as the file is read; nothing on disc changes. The file keeps its size:
// what a shorter message leaves over becomes spaces after its closing bracket, where the
// game skips them.
#include "game.h"

#if GAME_VBFA
#include "vbfa_text.h"

#include <iterator>
#include <string_view>

namespace vbfa::text
{
    namespace
    {
        struct Line { std::string_view from, to; };
        const Line kLines[] = {
            // Italian: a translator's note left in the names of three moves' buttons.
            { "{(Xbox) Pulsanti mossa\r\n(Sony) Tasti mossa}", "{Pulsanti mossa}" },
            // English: the others say "player profile" already.
            { "{Gamer profile not signed in. Progress will not be saved.}", "{Profile not signed in. Progress will not be saved.}" },
        };
    }

    bool IsGameText(const std::string& lowerName) { return lowerName == "globals.txt"; }

    int Patch(std::string& file)
    {
        int count = 0;
        for (auto& line : kLines)
            for (size_t at = 0; (at = file.find(line.from, at)) != std::string::npos; at += line.from.size(), count++)
            {
                std::string to(line.to);
                to.resize(line.from.size(), ' ');
                file.replace(at, to.size(), to);
            }
        return count;
    }
}
#endif
