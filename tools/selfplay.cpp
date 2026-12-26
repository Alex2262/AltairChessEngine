// Reproducible self-play for one engine process. See SELFPLAY.md for usage.
// Packed little-endian game and root traces, version 1.
#include "datagen.h"
#include "evaluation_classic.h"
#include <array>
#include <algorithm>
#include <bit>
#include <charconv>
#include <ctime>
#include <filesystem>
#include <string_view>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <vector>
#include <cmath>
using u8=uint8_t; using u16=uint16_t; using u32=uint32_t; using u64=uint64_t;
using Board=std::array<u8,32>;
enum End: u8 {badstart=1, repeated_opening, unbalanced, failed_search, checkmate, stalemate, mate_score,
             win_count, fifty, repetition, length, drawish};
enum Bits: u8 { in_check=1, capture=2, ep_capture=4, promotion=8, adjudicated=16, revisited=32 };

#pragma pack(push,1)
struct Root {
    Board board;
    u8 stm,ep,rights,clock;
    int32_t mover_score;
    u32 nodes;
    u16 move, ply, depth;
    u8 flags;
};
struct Game {
    u64 id, seed, family;
    u32 budget;
    int32_t dfrc;
    u8 random_plies, opening_plies;
    u16 line[9];
    Board start;
    u8 ep,rights,clock,stm;
    u8 rook[4];
    int32_t verify_score;
    u32 verify_nodes;
    u64 play_nodes, offset;
    u16 roots, total_ply;
    u8 end, wdl, accepted;
    double cpu; // includes failed attempts, opening verification, play & per-root capture
};
#pragma pack(pop)
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(Root)==51 && sizeof(Game)==131);
static_assert(EMPTY==12 && BLACK==1);

static void require(bool ok,const char* message){if(!ok) throw std::runtime_error(message);}
static u64 mix(u64 x) {
    x+=UINT64_C(0x9e3779b97f4a7c15);
    x=(x^(x>>30))*UINT64_C(0xbf58476d1ce4e5b9);
    x=(x^(x>>27))*UINT64_C(0x94d049bb133111eb);
    return x^(x>>31);
}
static Board pack(const Position& p,int variant=0){
    Board b{};
    const int mask=(variant&1?7:0)^(variant&2?56:0);
    for (int i=0;i<64;i++){
        int v=p.board[i^mask];
        if((variant&2)&&v!=EMPTY) v=(v+6)%12;
        b[i/2]|=u8(v<<(4*(i%2)));
    }
    return b;
}
static u64 family(const Position& p,bool dfrc){
    Board best=pack(p);
    for (int j=1;j<=3;j++) best=std::min(best,pack(p,j));
    u64 x=dfrc?1:2;
    for(u8 v:best)x=(x^v)*UINT64_C(1099511628211);
    return mix(x);
}
static double clock_s(){
#ifdef _WIN32
    return double(std::clock())/CLOCKS_PER_SEC;
#else
    struct timespec t{};
    require(0==clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&t),"no CPU clock");
    return double(t.tv_sec)+double(t.tv_nsec)*1e-9;
#endif
}
struct Match {
    Datagen_Thread w;
    std::vector<Root> examples;
    Match() {
        w.initialize_engine();
        examples.reserve(MAX_DG_GAME_LENGTH);
        w.engine->hard_node_limit=800000;
        w.engine->hard_time_limit=TIME_INF;
    }
    void reset(int dfrc){
        w.begin_game(dfrc);
        auto& s=w.engine->thread_states[0];
        s.position.clear_state_stack();
        w.engine->search_results={};
    }
    bool legal(std::vector<Move>* choices){
        auto& s=w.engine->thread_states[0];
        auto& p=s.position;
        auto& save=p.state_stack[0];
        p.set_state(save,s.fifty_move);
        p.get_pseudo_legal_moves<Movegen::All,true>(w.scored_moves);
        for(auto m:w.scored_moves){
            bool ok=p.make_move(m.move,save,s.fifty_move);
            p.undo_move(m.move,save,s.fifty_move);
            if(ok) {
                if(choices) choices->push_back(m.move);
                else return true;
            }
        }
        return choices && !choices->empty();
    }
    SearchResults& analyze(u32 limit) {
        auto& e=*w.engine;
        auto& s=e.thread_states[0];
        auto before=s.position.hash_key;
        auto ply=s.game_ply;
        auto fifty=s.fifty_move;
        e.soft_node_limit=limit;
        e.soft_time_limit=TIME_INF;
        e.search_results={};
        search(e);
        auto& r=e.search_results;
        require(r.node_count>0 && r.node_count<UINT32_MAX && r.depth_reached>0,"invalid search count");
        require(before==s.position.hash_key&&ply==s.game_ply&&fifty==s.fifty_move,"search changed position");
        require(s.repetition_table[ply]==s.position.repetition_key(),"search changed history");
        return r;
    }
    void start_record(Game& g){
        auto& s=w.engine->thread_states[0];
        auto& p=s.position;
        g.start=pack(p);g.stm=p.side;g.ep=p.ep_square;g.rights=p.castle_ability_bits;g.clock=s.fifty_move;
        for(int i=0;i<4;i++)g.rook[i]=p.starting_rook_pos[i/2][i%2];
    }
    End play(Game& g) {
        examples.clear();
        PRNG rng(g.seed);
        g.dfrc=(rng.rand64()%100<50?int(rng.rand64()%(960*960)):-1);
        g.random_plies=8+(rng.rand64()&1);
        g.wdl=255;
        reset(g.dfrc);
        auto& s=w.engine->thread_states[0];
        auto& p=s.position;
        if(g.dfrc!=-1)g.family=family(p,true);
        std::vector<Move> choices;
        choices.reserve(MAX_MOVES);
        for(int i=0;i<g.random_plies;i++) {
            choices.clear();
            if(!legal(&choices))return badstart;
            Move move=choices[rng.rand64()%choices.size()];
            g.line[i]=move.internal_move();
            g.opening_plies++;
            w.play_move(move);
            if(i==3&&g.dfrc==-1)g.family=family(p,false);
            if(s.detect_repetition(3))return repeated_opening;
        }
        start_record(g);
        if(!legal(nullptr))return badstart;

        // Clear the opening screen's search state before playing the game.
        auto& v=analyze(10000);
        g.verify_score=v.score;
        g.verify_nodes=v.node_count;
        if(std::abs(v.score)>=300)return unbalanced;
        reset(g.dfrc);
        for(int i=0;i<g.random_plies;i++)w.play_move(Move(g.line[i]));
        require(g.start==pack(p)&&g.ep==p.ep_square&&g.rights==p.castle_ability_bits&&
                g.clock==s.fifty_move&&g.stm==p.side,"opening replay");
        int streak=0;
        for(;;){
            bool check=p.is_attacked(p.get_king_pos(p.side),p.side);
            if(!legal(nullptr)){
                g.wdl=check?(p.side==WHITE?0:2):1;
                return check?checkmate:stalemate;
            }
            auto& r=analyze(g.budget);
            g.play_nodes+=r.node_count;
            const auto move=r.best_move;
            if(move==NO_MOVE)return failed_search;
            const auto side=p.side;
            const auto score=r.score;
            Root item{};
            item.board=pack(p);item.stm=side;item.ep=p.ep_square;item.rights=p.castle_ability_bits;item.clock=s.fifty_move;
            item.mover_score=score;item.nodes=r.node_count;item.move=move.internal_move();item.ply=s.game_ply;
            item.depth=r.depth_reached;
            item.flags=(check?in_check:0)|(move.is_capture(p)?capture:0)|(move.type()==MOVE_TYPE_EP?ep_capture:0)|
                (move.type()==MOVE_TYPE_PROMOTION?promotion:0)|(s.detect_repetition(2)?revisited:0);
            w.play_move(move);

            // Same termination order as src/datagen.cpp. An adjudication overrides a win with a draw when appropriate.
            EvaluationInformation info{};
            initialize_evaluation_information(p,info);
            End end{};
            if(std::abs(score)>=32000)end=mate_score;
            else if(std::abs(score)>=2000){
                if(++streak>=3)end=win_count;
            } else streak=0;
            if(end)g.wdl=((score>0)==(side==WHITE))?2:0;
            if(s.fifty_move>=100)end=fifty;
            else if(s.detect_repetition(3))end=repetition;
            else if(s.game_ply>=MAX_DG_GAME_LENGTH)end=length;
            else if(s.fifty_move>=20&&evaluate_drawishness(p,info)==0.0)end=drawish;
            if(end>=fifty)g.wdl=1;
            if(end)item.flags|=adjudicated;
            examples.push_back(item);
            if(end)return end;
        }
    }
};

template<class T>
static T number(std::string_view input) {
    T value{};
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, value);
    require(result.ec == std::errc{} && result.ptr == end, "expected an unsigned decimal integer in range");
    return value;
}

int main(int argc,char** argv) try {
    require(argc==7,"usage: selfplay PREFIX SEED FIRST_ID STRIDE SOFT_NODES ATTEMPTS");
    std::string prefix=argv[1];
    const auto seed=number<u64>(argv[2]),stride=number<u64>(argv[4]);
    auto id=number<u64>(argv[3]);
    const auto limit=number<u32>(argv[5]),count=number<u32>(argv[6]);
    require(stride && count && (limit>=100&&limit<=20000),
            "stride and attempts must be positive, soft nodes must be 100..20000");
    require(count-1 <= (std::numeric_limits<u64>::max()-id)/stride,"attempt ID overflow");
    require(!prefix.empty() && !std::filesystem::exists(prefix+".games") &&
            !std::filesystem::exists(prefix+".roots"), "choose a new output prefix");
    std::ofstream games(prefix+".games",std::ios::binary),roots(prefix+".roots",std::ios::binary);
    require(bool(games)&&bool(roots),"file open");
    Match m;
    u64 offset=0;
    u64 ok=0,quiet=0;
    for(u32 i=0;i<count;i++,id+=stride){
        double start=clock_s();
        Game g{};
        g.id=id;g.seed=mix(seed+id);g.budget=limit;g.offset=offset;
        require(g.seed!=0,"zero seed");
        g.end=m.play(g);
        g.total_ply=m.w.engine->thread_states[0].game_ply;
        g.roots=m.examples.size();
        require(g.end!=failed_search,"no move at nonterminal");
        g.accepted=g.wdl<=2&&g.total_ply>=15;
        roots.write(reinterpret_cast<const char*>(m.examples.data()),sizeof(Root)*g.roots);
        offset+=g.roots;
        ok+=g.accepted;
        if(g.accepted)for(auto& r:m.examples)quiet+=(r.flags&31)==0;
        g.cpu=clock_s()-start;
        games.write(reinterpret_cast<const char*>(&g),sizeof(Game));
        require(bool(games)&&bool(roots),"trace file write");
    }
    roots.close();games.close();
    require(bool(games)&&bool(roots),"trace file close");
    std::cout<<"attempts="<<count<<" accepted="<<ok<<" quiet="<<quiet<<" roots="<<offset<<" cpu="<<clock_s()<<std::endl;
    return 0;
} catch(std::exception& e) {
    std::cerr<<e.what()<<std::endl;
    return 1;
}
