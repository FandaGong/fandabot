# fandabot
for unsw battlecode


prompt for contextless ai:
Overview The probe has landed at the bottom of the ocean depths, and through the
camera you can see hundreds upon thousands of pearls, scattered amongst the sea
floor. Deep sea dragons live here too, so in order to blend in, you and your
team will be controlling a group of magnificent leviathan-like automata.

Each of your serpentine machines can collect pearls to grow in length; at the
end of the mission, your longest robot (and its pearls) will be extracted back
to the surface.

As such, compete with other teams to stay alive and obtain the longest dragon!

https://game.battlecode.au/docs/structure

Structure Rounds and Turns Each game lasts at most 500 rounds. Within each
round, every currently living dragon will perform some number of actions. One of
these time steps is known as a turn.

Turns are carried out in ascending order of dragon ID. This means on a given
dragon's turn, all dragons with lesser IDs have already acted, and all dragons
with greater IDs have not. For more details about the game loop, see Execution
Order.

Scoring Each game has three possible outcomes: team A wins, team B wins, or a
draw.

Your team is eliminated when all of your dragons perish. Upon the elimination of
any team, the game automatically ends, regardless of the current round number.
If exactly one team is eliminated, the other wins. If both teams are eliminated
in the same round, the game is a draw. Otherwise, after 500 rounds, the winner
is decided by the following tiebreaks in order:

The team with the longest living dragon. The team with the greatest total length
across all of its dragons. Draw (no winning team decided).

Game Map Dimensions Games will be played on maps which are two-dimensional
rectangular grids. Both width and height will be between 10 and 64 cells
inclusive.

The top left corner will be denoted with coordinates (0, 0), with the
x-coordinate increasing towards the right and the y-coordinate increasing down.
North is oriented upwards.

Dragons can query the dimensions of the map as follows:

Python C C++ Copy Code auto [width, height] = game.get_map_size(); Symmetry To
ensure fairness between teams, each map is guaranteed to be symmetric. This will
either be via vertical mirroring, horizontal mirroring, or a 180 degree
rotation.

Dragons are not able to easily query the symmetry of the map; that one's up to
you!

Topology The map edges 'wrap around'; specifically, a dragon that moves outside
the bounds of the map will find itself on the other side.

On any sort of visual representation of a map, this is denoted by dashed lines
running down the east and south borders. Nothing renders on these borders
(instead, see their equivalent west and north borders respectively).

R2 A dragon can keep moving right past the east border. Composition Maps are
composed of tiles and edges. Again, note that edges along the east and north map
border are equivalent to their west and north counterparts (as dictated by the
wrap-around).

See Pearls for information about certain tiles, and Kelp and Portals for
information about nonempty edge types.

Pearls Pearls are the sole resource available, and are used to increase the
length of dragons.

Pearl Spawning Each tile has a countdown which is visible to all dragons which
can inspect the tile (see Vision). This countdown represents the number of
rounds until said tile next attempts to spawn a pearl. Thus, each round the
countdown decrements by 1. Countdowns are decremented at the start of each
round, before any dragon moves (see Execution order). When the countdown reaches
zero, the tile attempts to spawn a pearl. Regardless of the outcome of this
attempt, the countdown resets.

An attempt to spawn a pearl succeeds only when the tile is empty (i.e. no dragon
segments nor pearls occupy it).

Resetting the countdown involves drawing uniformly at random from [min_gap,
max_gap]. These values are tile-specific properties set on the map, but are not
publicly visible to dragons. A tile with max_gap 0 never spawns pearls and
always reports a countdown of -1.

R1 The marked tile's countdown reaches zero while it is empty, and so a pearl
spawns. Python C C++ Copy Code unswbc::Tile const* soonest = nullptr; for (auto
const& tile : ct.get_tiles()) { if (tile.get_pearl_time() < 0) { continue; //
never spawns } if (!soonest || tile.get_pearl_time() <
soonest->get_pearl_time()) { soonest = &tile; } }

if (soonest) { auto const where = soonest->get_position();
ct.set_indicator_string("pearl at " + std::to_string(where.x) + "," +
std::to_string(where.y) + " in " + std::to_string(soonest->get_pearl_time())); }
Symmetric Pearls On a symmetric map, each tile shares a countdown with its
mirror image, so pearls will attempt to spawn symmetrically. Of course, if one
of the tiles is blocked when the countdown reaches 0, a pearl will only spawn on
the other tile.

Death When a dragon dies, it will drop half its length in pearls. See Death for
more.

Kelp and Portals Kelp and portals exist on the edges between tiles, not the
tiles themselves. This includes the edges along the map border.

R2 This poor dragon travels through a portal, straight into kelp. Kelp Kelp is
the first type of special edge. Their job is to function as barriers; in
particular, a dragon cannot pass from one tile to another across a kelp edge. If
it tries, it dies (hit wall) and drops pearls like any other dead dragon.

Kelp is a plant. There are no other special properties of kelp.

Python C C++ Copy Code bool is_safe(unswbc::Controller const& ct,
unswbc::Direction direction) { auto const here = ct.get_position(); auto const*
tile = ct.get_tile(here); if (!tile) { return false; }

if (!tile->get_edge(direction).is_passable())
{
    return false;
}

auto const* ahead = ct.get_tile(here.add_dir(direction));
return !ahead || !ahead->get_dragon();

} Portals Portals are the second type of special edge, and they allow for quick
traversal of the map, conditional on your bravery. Each portal has an ID, which
is an almost-unique non-negative integer. Exactly one other portal shares the
same ID: these two portals are connected.

There are a couple constraints on connected portals. A pair of connected portals
are guaranteed to have the same orientation (i.e. both lying along a vertical
edge or a horizontal edge). Furthermore, both portals either lie on the map's
line of symmetry, or both lie off it. This ensures that each portal maps to
exactly one other portal without ambiguity.

Portals are double-sided, so you can enter from either side. Entering a portal
from the left causes the head of your dragon to emerge from the right, and vice
versa. The corresponding behaviour for vertically oriented portals is left as an
exercise for you.

Dragons cannot see through to the other side of portals (see Vision), so it
usually won't know what's on the other side.

Sonar travels through portals.

Python C C++ Copy Code auto const& edge = tile->get_edge(direction); if
(edge.is_portal()) { ct.output_log("portal", edge.get_portal_id(), "to the",
direction); }

Vision Every dragon can only see the 7 by 7 square of tiles centred on its head;
that is, all 49 tiles with a Chebyshev distance no greater than 3. This vision
square wraps around the map as well due to its topology.

Again, note that vision does not extend to the far side of a portal, which is
visible only if it is within three tiles of the head by ordinary distance.

R0 A visualisation of a dragon's vision square as it moves. Note the
interactions with portals and map borders. Vision Information For each tile in
view, the dragon receives its (absolute) coordinates, its contents (pearls and
dragon parts), its pearl countdown (see Pearls) and its four edges (see Kelp and
Portals).

Python C C++ Copy Code auto const* tile = ct.get_tile(pos); // nullptr when pos
is outside the window

tile->get_position(); // board coordinates, already wrapped
tile->get_pearl_time(); // rounds until a pearl spawns here; -1 if never
tile->has_pearl(); // true if a pearl is on it now

auto const& edge = tile->get_edge(unswbc::Direction::NORTH); edge.is_passable();
// false if it is kelp edge.is_portal(); // true if crossing it teleports you
edge.get_portal_id(); // id shared with the partner edge; -1 if not a portal

if (auto const* part = tile->get_dragon()) // nullptr if no dragon is on it {
part->get_team(); // Team::A or Team::B part->get_id(); // which dragon
part->is_head(); // true for the head part->get_dir(); // head: its heading;
body: the way to the head } A turn that steps onto a neighbouring pearl when it
can see one, and onto a tile with no dragon on it otherwise:

Python C C++ Copy Code auto const here = ct.get_position(); unswbc::Direction
fallback = unswbc::Direction::NORTH;

for (auto const direction : unswbc::Direction::get_direction_list()) { auto
const* tile = ct.get_tile(here.add_dir(direction)); if (!tile) { continue; }

if (tile->has_pearl())
{
    ct.make_move(direction);
    return;
}
if (!tile->get_dragon())
{
    fallback = direction;
}

}

ct.make_move(fallback);

Movement Movement is considered a type of action that a dragon can perform on a
turn. Note that each dragon must output at least one action per turn (only the
last one is actually performed; see Death for a list of death conditions). The
only other type of action which can be performed is splitting.

Movement, like all other unit actions, is performed only once the turn is
complete.

Standard Movement

R0 Dragons move eastwards. Each dragon can move one tile in any cardinal
direction (north, east, south, west) each turn. This causes the head to move in
said direction, with the rest of the body following along.

Dragons can even move backwards, though doing so causes its head to squeeze into
its own neck, a move which often proves fatal.

A dragon's facing direction is the direction of its head from its first body
(non-head) segment. The facing direction of its body segments is defined
similarly (direction to the next segment towards the head).

Python C C++ Raw Copy Code ct.make_move(unswbc::Direction::EAST); Eating Pearls

R0 A dragon eats a pearl and grows longer by a unit. When a dragon moves its
head onto a pearl, the pearl is automatically eaten and the tail does not
advance that turn. In other words, the dragon grows a body segment.

Eating pearls is the only way to gain length.

Collisions

R0 Everyone dies via various means except the orange dragon. A dragon dies if
its head moves into any obstacles. This includes kelp, any segment of another
dragon, or any segment of itself.

Note that this death condition is checked before any actual movement. This means
a dragon will die moving into own tail, even if the tail would have moved out of
the way in the same turn.

If the destination contains another dragon's head, both dragons die, regardless
of their team.

Python C C++ Copy Code auto const* ahead = ct.get_tile(here.add_dir(direction));
if (auto const* part = ahead ? ahead->get_dragon() : nullptr) { //
part->is_head() means both of us die continue; } A dragon that dies drops pearls
along its body. See Death for more information.

Sprinting

R2 Dragon decides to sprint north + north + east. Dragons may decide to move
several times in one turn in varying directions.

Although all moves happen within a single turn, collision checking (and pearl
eating) is performed at every step. This means that in theory, a dragon might
die performing NNE, but live with ENN, even though they target the same
destination.

Every additional move costs a unit segment of the sprinting dragon. More
rigorously, moving x steps in a turn removes x - 1 segments.

Python C C++ Raw Copy Code ct.make_moves({ unswbc::Direction::NORTH,
unswbc::Direction::NORTH, unswbc::Direction::EAST, }); Death by Sprint

R0 Dragon implodes due to oversprinting. A move with more steps than the dragon
can pay for is not truncated. The dragon will perform the steps that can be paid
for, and then will pay for the next step with its own life.

Previous Vision

plitting Splitting is another action that dragons can perform. A dragon can only
perform one action per turn.

R3 A length 6 dragon splits. The parent continues east. The child leaves west,
head first, from the old tail. A dragon may split itself to create a new dragon
on its team. Note that the minimum length for any dragon is 2. The child
consists of the parent's rear segments in reverse order, so the parent's old
tail becomes the child's head and the child faces away from the parent.

The child receives the next unused dragon id, and takes its first turn later in
the same round. The child is controlled by a brand new instance of your program,
and has no memory of the parent.

Constraints A split is legal only if all of the following hold:

The child has length at least 2. SPLIT 1 is never legal. The parent has length
at least 2 after the split. A dragon of length 6 may split 2, 3 or 4. The team
has fewer than 64 living dragons. Requesting an illegal split kills the parent
with no valid action.

Python C C++ Raw Copy Code if (ct.can_split(2)) { ct.do_split(2); } else {
ct.make_move(unswbc::Direction::NORTH); }

Sonar
Sending



R2
Two teammates. Each turn the ray leaves the sender and stops at the first body it meets.
Each turn a dragon may send up to four sonars, one in each direction: N, E, S and W. Each sonar is an unsigned 64-bit integer. After the dragon's action has been applied, if the dragon is still alive, the sonars are cast in the order N, E, S, W. Each one travels in a straight line from the head. Sonars wraps around the board, passes through portals, and stops at the first kelp or dragon part it hits. If it hits a dragon, the message is delivered to that dragon, which may be the sender itself. If it reaches no dragon within WIDTH + HEIGHT tiles, it is lost.

Python
C
C++
Raw
Copy Code
ct.send_sonar(unswbc::Direction::EAST, 1806);
ct.send_sonar(unswbc::Direction::NORTH, 1ull << 40);

for (auto const message : ct.get_sonar_messages())
{
    ct.output_log("heard", message);
}

auto const echoes = ct.get_sonar_echoes();
ct.output_log("enemy heads found:", echoes.enemy_head);
Edge cases
Dragons have extremely high refractive indices, exhibiting Total Internal Refraction. Thus, sending a sonar into its own body will cause the sonar to exit at the tail, following the direction that the tail is pointing. Example: a east-ward facing dragon issuing a westward sonar will have its sonar emitted through its tail instead, directed at whichever direction the tail is facing.

If you send two sonars in the same direction, only the last one is sent.

Receiving



R1
The first message reaches our friend, but then an enemy gets in the way and intercepts all our later messages.
Sonars are read at the start of the recipient's next turn. A dragon with a higher id than the sender therefore receives the signal later in the same round, and a dragon with a lower id receives it in the following round. Several sonars may arrive in one turn, in the order they were sent. A signal is lost if the sender died during its move, since no signal is cast, or if it reached nothing. The replay shows the ray in either case. A signal may be received by a dragon on either team. No information about the sender or team is carried.

Echoes
At the start of its next turn, the sender gets the counts for each kind of thing its sonars stopped on. A sonar that reached nothing adds no count.

Kind	The sonar stopped because
kelp	it hit kelp
ally	it hit the body of a dragon on your team, your own included
ally_head	it hit the head of a dragon on your team
enemy	it hit the body of a dragon on the other team
enemy_head	it hit the head of a dragon on the other team
As an example, if a dragon sent 4 sonar beams, 2 of them hit kelp, and one of them hit and ally's body, and the last sonar beam hit nothing, the counts will be 2, 1, 0, 0, 0 respectively.

Death A dragon dies when its head collides with something, or when its program
fails to produce a valid action on its turn.

Causes of Death Reason	Cause Hit Wall	Moved into kelp. Hit Self	Moved into its
own body, including its tail. Hit Other Body	Moved into a segment of another
dragon from any team. Head to Head	Moved into another dragon's head, causing
both dragons to die. No Valid Action	Requested a sprint it could not pay for,
requested an illegal split, produced a malformed command, or outputted no
action. Mandatory Action The engine treats a turn with no valid action as
suicide. Any dragon whose program crashes or outputs nothing (or garbage) will
be killed. Dragons which fail to end their turn before the time limit but have
outputted at least one valid action will experience a different fate (see
Timeouts).

Pearl Dropping Upon death, dragons exhibit a startling phenomenon: starting from
their head, every second body segment crystallises into pearls. A dragon of
length L therefore drops ⌈L/2⌉ pearls.

R1 A dragon dies and drops pearls at every second segment.

helper.hpp:

#pragma once

#include  #include  #include  #include  #include  #include  #include  #include 
#include  #include  #include <string_view> #include  #include <unordered_map>
#include  #include 

namespace unswbc {

// Limits the engine holds every game to. struct Constants { static constexpr
int MAX_ROUNDS = 500; static constexpr int VISION_RADIUS = 3; static constexpr
int VISION_SIZE = 2 * VISION_RADIUS + 1; static constexpr int INITIAL_LENGTH
= 3; static constexpr int MIN_SIZE = 2; };

// The protocol's direction letters. class Direction { public: enum Value : char
{ NORTH = 'N', EAST = 'E', SOUTH = 'S', WEST = 'W' }; Value value;

// Throws if the letter is not one of N, E, S or W.
Direction(Value value) : value(value) {
    if (value != NORTH && value != EAST && value != SOUTH && value != WEST)
        throw std::invalid_argument("invalid direction");
}
Direction(char value) : Direction(static_cast<Value>(value)) {}
constexpr bool operator==(Direction const&) const = default;

// North, east, south and west, in that order.
static std::array<Direction, 4> get_direction_list() {
    static std::array<Direction, 4> const direction_list{NORTH, EAST, SOUTH, WEST};
    return direction_list;
}

// The step this direction makes, as dx east and dy south.
std::pair<int, int> get_offset() const {
    switch (value) {
    case NORTH: return {0, -1};
    case EAST:  return {1, 0};
    case SOUTH: return {0, 1};
    default:    return {-1, 0};
    }
}

Direction get_opposite() const {
    return value == NORTH ? Direction(SOUTH)
         : value == EAST  ? Direction(WEST)
         : value == SOUTH ? Direction(NORTH)
                          : Direction(EAST);
}
Direction get_left() const {
    return value == NORTH ? Direction(WEST)
         : value == EAST  ? Direction(NORTH)
         : value == SOUTH ? Direction(EAST)
                          : Direction(SOUTH);
}
Direction get_right() const {
    return value == NORTH ? Direction(EAST)
         : value == EAST  ? Direction(SOUTH)
         : value == SOUTH ? Direction(WEST)
                          : Direction(NORTH);
}

};

inline std::ostream& operator<<(std::ostream& stream, Direction direction) {
return stream << direction.value; }

// The protocol's team letters. class Team { public: enum Value : char { A =
'A', B = 'B' }; Value value;

// Throws if the letter is not A or B.
Team(Value value) : value(value) {
    if (value != A && value != B)
        throw std::invalid_argument("invalid team");
}
Team(char value) : Team(static_cast<Value>(value)) {}
constexpr bool operator==(Team const&) const = default;

Team get_enemy_team() const {
    return value == B ? A : B;
}

};

class Game; class Controller;

inline Game* game = nullptr; inline Controller* ct = nullptr;

// Board coordinates, with y growing south from 0 at the top. struct Position {
int x = 0, y = 0;

Position() = default;
Position(int x, int y) : x(x), y(y) {}
constexpr bool operator==(Position const&) const = default;

// The tile one step away, wrapped around the map.
Position add_dir(Direction direction) const;
bool is_in_map() const;
// True if the position is inside the dragon's window this turn.
bool is_in_vision() const;

};

struct PositionHash { std::size_t operator()(Position const& position) const {
auto const x = static_caststd::uint32_t(position.x); auto const y =
static_caststd::uint32_t(position.y); return (static_caststd::uint64_t(x)
<< 32U) | y; } };

// The board, and the round being played. class Game { public: int round_num
= 1; int width, height; int unit_limit;

Game(int width, int height, int unit_limit) : width(width), height(height), unit_limit(unit_limit) {}

int get_round_num() const { return round_num; }
// Width then height.
std::pair<int, int> get_map_size() const { return {width, height}; }
int get_unit_limit() const { return unit_limit; }

};

inline Position Position::add_dir(Direction direction) const { if (!game) throw
std::runtime_error("game is not initialised"); auto const [dx, dy] =
direction.get_offset(); auto const wrap = [](int value, int size) { return
(value % size + size) % size; }; return {wrap(x + dx, game->width), wrap(y + dy,
game->height)}; }

inline bool Position::is_in_map() const { if (!game) throw
std::runtime_error("game is not initialised"); return x >= 0 && y >= 0 && x <
game->width && y < game->height; }

// A segment of a dragon, standing on a tile. class DragonPart { public:
Position position; int dragon_id; Team team; Direction dir; bool is_dragon_head;

DragonPart(Position position, int dragon_id, Team team, Direction direction, bool is_dragon_head)
    : position(position), dragon_id(dragon_id), team(team), dir(direction), is_dragon_head(is_dragon_head) {}

Position get_position() const { return position; }
int get_id() const { return dragon_id; }
Team get_team() const { return team; }
// The way this segment faces.
// A head's facing is its heading, a body segment's points towards the head.
Direction get_dir() const { return dir; }
bool is_head() const { return is_dragon_head; }

};

// What lies on the edge between two tiles. enum class EdgeType { EMPTY, KELP,
PORTAL, };

// One side of a tile, which a dragon crosses to leave it. class Edge { public:
bool is_horizontal = false; EdgeType edge_type = EdgeType::EMPTY; std::optional
portal_id;

Edge() = default;
Edge(bool is_horizontal, EdgeType edge_type, std::optional<int> portal_id = std::nullopt)
    : is_horizontal(is_horizontal), edge_type(edge_type), portal_id(portal_id) {}

// False for kelp.
bool is_passable() const { return edge_type != EdgeType::KELP; }
// True if crossing the edge teleports the dragon to the partner edge.
bool is_portal() const { return edge_type == EdgeType::PORTAL; }
EdgeType get_edge_type() const { return edge_type; }
// -1 when the edge is not a portal.
int get_portal_id() const { return portal_id.value_or(-1); }

};

// One of the 49 tiles the dragon can see this turn. class Tile { public:
Position position; int pearl_time = 0; bool pearl = false; std::optional
dragon_part; std::array<Edge, 4> edges{}; // {NORTH, EAST, SOUTH, WEST}

Tile(Position position, std::optional<DragonPart> dragon_part = std::nullopt, int pearl_time = 0, bool has_pearl = false,
     std::array<Edge, 4> edges = {})
    : position(position), pearl_time(pearl_time), pearl(has_pearl), dragon_part(std::move(dragon_part)),
      edges(std::move(edges)) {}

Edge const& get_edge(Direction direction) const {
    return edges[get_direction_index(direction)];
}
Edge& get_edge(Direction direction) {
    return edges[get_direction_index(direction)];
}
// Null if no dragon segment is on the tile.
DragonPart const* get_dragon() const {
    return dragon_part.has_value() ? &*dragon_part : nullptr;
}
DragonPart* get_dragon() {
    return dragon_part.has_value() ? &*dragon_part : nullptr;
}
bool has_pearl() const { return pearl; }
// Rounds until a pearl tries to spawn; -1 if it never does.
int get_pearl_time() const { return pearl_time; }
Position get_position() const { return position; }

private: static std::size_t get_direction_index(Direction direction) { switch
(direction.value) { case Direction::NORTH: return 0; case Direction::EAST:
return 1; case Direction::SOUTH: return 2; default: return 3; } } };

// The 7x7 window of tiles the dragon can see. class Vision { public:
std::vector tiles; std::unordered_map<Position, std::size_t, PositionHash>
tiles_by_position;

Vision(std::vector<Tile> tiles = {},
       std::unordered_map<Position, std::size_t, PositionHash> tiles_by_position = {})
    : tiles(std::move(tiles)), tiles_by_position(std::move(tiles_by_position)) {
    if (this->tiles_by_position.empty()) {
        for (std::size_t index = 0; index < this->tiles.size(); index++) {
            auto const [_, inserted] = this->tiles_by_position.emplace(this->tiles[index].position, index);
            if (!inserted)
                throw std::runtime_error("duplicate tile position");
        }
    }
}

// Row by row, starting three tiles north and three west of the head.
std::vector<Tile> const& get_tiles() const { return tiles; }

// Null outside the 7x7 window.
Tile const* get_tile(Position position) const {
    auto const tile_index = tiles_by_position.find(position);
    return tile_index == tiles_by_position.end() ? nullptr : &tiles[tile_index->second];
}
Tile* get_tile(Position position) {
    auto const tile_index = tiles_by_position.find(position);
    return tile_index == tiles_by_position.end() ? nullptr : &tiles[tile_index->second];
}

};

// What the dragon knows about itself and what it can see this turn. class
Controller { public: int length = Constants::INITIAL_LENGTH; int unit_count = 1;
int unit_limit; DragonPart head; Vision vision; std::vectorstd::uint32_t
sonar_messages;

Controller(int dragon_id, Team team, Direction direction, Vision vision, int unit_limit,
           std::vector<std::uint32_t> sonar_messages = {})
    : unit_limit(unit_limit), head(Position(0, 0), dragon_id, team, direction, true),
      vision(std::move(vision)), sonar_messages(std::move(sonar_messages)) {}

// Segments, head included.
int get_length() const { return length; }
// Living dragons on this dragon's team.
int get_unit_count() const { return unit_count; }
DragonPart& get_head() { return head; }
DragonPart const& get_head() const { return head; }
// Unique within the game, and a split child gets the next one.
int get_id() const { return head.dragon_id; }
Team get_team() const { return head.team; }
Direction get_dir() const { return head.dir; }
// Where the dragon's head is.
Position get_position() const { return head.get_position(); }

Vision& get_vision() { return vision; }
Vision const& get_vision() const { return vision; }

std::vector<Tile> const& get_tiles() const { return vision.get_tiles(); }
// Null outside the 7x7 window.
Tile const* get_tile(Position position) const { return vision.get_tile(position); }
Tile* get_tile(Position position) { return vision.get_tile(position); }

// The last action printed in a turn is the one the engine applies.
void make_move(Direction direction) {
    std::cout << "MOVE " << direction.value << "\n";
}
// One tile per direction, all in this turn.
// The helper sends whatever you pass, and a sprint of n steps costs n-1
// segments, so the dragon must be longer than n.
void make_moves(std::vector<Direction> const& directions) {
    std::cout << "MOVE ";
    for (Direction direction : directions)
        std::cout << direction.value;
    std::cout << "\n";
}
// True if child_size segments can be split off this turn.
bool can_split(int child_size) const {
    return Constants::MIN_SIZE <= child_size && length - child_size >= Constants::MIN_SIZE && unit_count < unit_limit;
}
// Splits child_size segments off the tail as a new dragon.
// The child is those segments reversed, and takes its own turn later in
// the same round.
void do_split(int child_size) {
    std::cout << "SPLIT " << child_size << "\n";
}
// Attaches a message to this turn, which the replay shows.
// Each line costs points, see the Timeouts page.
template <typename... Messages> void output_log(Messages const&... messages) {
    std::cout << "LOG";
    ((std::cout << " " << messages), ...);
    std::cout << "\n";
}
// Draws a dot on the board in the replay.
void draw_indicator_dot(Position position, int r, int g, int b) {
    std::cout << "DOT " << position.x << " " << position.y << " " << r << " " << g << " " << b << "\n";
}
// Draws a line on the board in the replay.
void draw_indicator_line(Position start, Position end, int r, int g, int b) {
    std::cout << "LINE " << start.x << " " << start.y << " " << end.x << " " << end.y << " " << r << " " << g << " " << b << "\n";
}
// Labels the dragon for this turn in the replay.
void set_indicator_string(std::string_view message) {
    std::cout << "INDICATOR " << message << "\n";
}
// This turn's messages, in the order they were sent.
std::vector<std::uint32_t> get_sonar_messages() const { return sonar_messages; }
// Pings along the dragon's facing once the turn's action is applied.
// Refuses a value that is not an unsigned 32-bit integer.
bool send_sonar(std::uint64_t message) {
    if (message > UINT32_MAX)
        return false;
    std::cout << "SONAR " << message << "\n";
    return true;
}

};

inline bool Position::is_in_vision() const { if (!game || !ct) throw
std::runtime_error("game and controller are not initialised"); if (!is_in_map())
return false; Position const centre = ct->get_position(); auto const wrap =
[](int value, int size) { return (value % size + size) % size; }; int const
column = wrap(x - (centre.x - Constants::VISION_RADIUS), game->width); int const
row = wrap(y - (centre.y - Constants::VISION_RADIUS), game->height); return
column < Constants::VISION_SIZE && row < Constants::VISION_SIZE; }

namespace parse_util {

inline std::unique_ptr controller_storage; inline std::unique_ptr game_storage;

inline std::vectorstd::string read_data_line() { for (std::string line;
std::getline(std::cin, line);) { if (auto const comment = line.find('#');
comment != std::string::npos) line.erase(comment); std::istringstream
stream(line); std::vectorstd::string parts; for (std::string part; stream >>
part;) parts.push_back(std::move(part));

    if (!parts.empty())
        return parts;
}
throw std::runtime_error("unexpected end of controller input");

}

inline std::vectorstd::string read_labelled(std::string_view label, std::size_t
value_count = 1) { auto parts = read_data_line(); if (parts.front() != label)
throw std::runtime_error("expected " + std::string(label) + ", got " +
parts.front()); if (parts.size() != value_count + 1) throw
std::runtime_error(std::string(label) + " requires " +
std::to_string(value_count) + " value(s)"); parts.erase(parts.begin()); return
parts; }

template  T parse_integer(std::string_view text) { T value{}; auto const [end,
error] = std::from_chars(text.data(), text.data() + text.size(), value); if
(error != std::errc{} || end != text.data() + text.size()) throw
std::runtime_error("invalid integer: " + std::string(text)); return value; }

inline Edge parse_edge(std::string_view value, bool is_horizontal) { if (value
== ".") return Edge(is_horizontal, EdgeType::EMPTY); if (value == "w") return
Edge(is_horizontal, EdgeType::KELP); int const portal_id = parse_integer(value);
if (portal_id < 0) throw std::runtime_error("portal IDs cannot be negative");
return Edge(is_horizontal, EdgeType::PORTAL, portal_id); }

inline char read_char_safe(std::string_view str) { if (str.empty()) throw
std::runtime_error("expected non-empty character token"); return str.front(); }

} // end namespace parse_util

// Reads the spawn block. The full buffer it sets is what makes a turn's //
output cost one write. inline std::tuple<Controller&, Game&> init() { // The
judge's stdout looks like a terminal, so it is line buffered unless // we ask
otherwise, and every line costs a write. One buffer, one write a // turn,
flushed by end_turn. Leave sync_with_stdio alone: it is what puts // std::cout
through this buffer. std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16); int const
dragon_id = parse_util::parse_integer(parse_util::read_labelled("ID").front());
Team const
team(parse_util::read_char_safe(parse_util::read_labelled("TEAM").front()));

auto const dimensions = parse_util::read_labelled("MAP", 2);
int const width = parse_util::parse_integer<int>(dimensions[0]);
int const height = parse_util::parse_integer<int>(dimensions[1]);
if (width <= 0 || height <= 0)
    throw std::runtime_error("map dimensions must be positive");
int const unit_limit = parse_util::parse_integer<int>(parse_util::read_labelled("UNIT_LIMIT").front());
if (unit_limit <= 0)
    throw std::runtime_error("UNIT_LIMIT must be positive");

parse_util::game_storage = std::make_unique<Game>(width, height, unit_limit);
parse_util::controller_storage = std::make_unique<Controller>(dragon_id, team, Direction::NORTH, Vision{}, unit_limit);
ct = parse_util::controller_storage.get();
game = parse_util::game_storage.get();
return {*ct, *game};

}

// Reads the next turn into the controller. False once the game is over or the
// dragon has died. inline bool update(Controller& controller, Game& game_state)
{ auto const continue_flag = parse_util::read_data_line(); if
(continue_flag.front() == "ENDGAME") return false; if (continue_flag.size()
!= 2) throw std::runtime_error("malformed: no round number");

game_state.round_num = parse_util::parse_integer<int>(continue_flag[1]);

Direction const current_direction(parse_util::read_char_safe(parse_util::read_labelled("DIR").front()));
controller.head.dir = current_direction;
controller.length = parse_util::parse_integer<int>(parse_util::read_labelled("LENGTH").front());
controller.unit_count = parse_util::parse_integer<int>(parse_util::read_labelled("UNIT_COUNT").front());
if (controller.unit_count <= 0 || controller.unit_count > controller.unit_limit)
    throw std::runtime_error("UNIT_COUNT must be between 1 and UNIT_LIMIT");

int const num_sonar_msgs = parse_util::parse_integer<int>(parse_util::read_labelled("NUM_MSGS").front());
if (num_sonar_msgs < 0)
    throw std::runtime_error("NUM_MSGS cannot be negative");
controller.sonar_messages.clear();
controller.sonar_messages.reserve(static_cast<std::size_t>(num_sonar_msgs));
for (int index = 0; index < num_sonar_msgs; index++) {
    auto const line = parse_util::read_data_line();
    if (line.size() != 1)
        throw std::runtime_error("missing sonar message value");
    controller.sonar_messages.push_back(parse_util::parse_integer<std::uint32_t>(line.front()));
}

std::vector<Tile> tiles;
std::unordered_map<Position, std::size_t, PositionHash> tile_indices;
tiles.reserve(Constants::VISION_SIZE * Constants::VISION_SIZE);
for (int index = 0; index < Constants::VISION_SIZE * Constants::VISION_SIZE; index++) {
    auto const values = parse_util::read_data_line();
    if (values.size() != 4)
        throw std::runtime_error("each vision tile requires: x y hasPearl pearlIn");

    int const x = parse_util::parse_integer<int>(values[0]);
    int const y = parse_util::parse_integer<int>(values[1]);
    int const has_pearl = parse_util::parse_integer<int>(values[2]);
    int const pearl_time = parse_util::parse_integer<int>(values[3]);
    if (has_pearl != 0 && has_pearl != 1)
        throw std::runtime_error("hasPearl must be 0 or 1");

    Position const position(x, y);
    if (tile_indices.contains(position))
        throw std::runtime_error("duplicate vision tile");

    tile_indices.emplace(position, tiles.size());
    tiles.emplace_back(position, std::nullopt, pearl_time, has_pearl == 1);
}

int const num_dragon_parts = parse_util::parse_integer<int>(parse_util::read_labelled("DRAGON_BODIES").front());
if (num_dragon_parts < 0)
    throw std::runtime_error("DRAGON_BODIES cannot be negative");

bool found_controller_head = false;
for (int index = 0; index < num_dragon_parts; index++) {
    auto const values = parse_util::read_data_line();
    if (values.size() != 6)
        throw std::runtime_error("each dragon part requires: team dragonId x y facing isHead");

    Team const team(parse_util::read_char_safe(values[0]));
    int const dragon_id = parse_util::parse_integer<int>(values[1]);
    Position const position(parse_util::parse_integer<int>(values[2]), parse_util::parse_integer<int>(values[3]));
    Direction const facing(parse_util::read_char_safe(values[4]));

    int const head_flag = parse_util::parse_integer<int>(values[5]);
    if (head_flag != 0 && head_flag != 1)
        throw std::runtime_error("isHead must be 0 or 1");

    auto const tile = tile_indices.find(position);
    if (tile == tile_indices.end())
        throw std::runtime_error("dragon part is outside the vision tiles");

    DragonPart part(position, dragon_id, team, facing, head_flag == 1);
    if (dragon_id == controller.get_id() && head_flag == 1) {
        controller.head = part;
        controller.head.dir = current_direction;
        found_controller_head = true;
    }
    tiles[tile->second].dragon_part = part;
}
if (!found_controller_head)
    throw std::runtime_error("controller head is missing from DRAGON_BODIES");

Position const head_position = controller.get_position();
auto const wrap = [](int value, int size) { return (value % size + size) % size; };
auto const tile_at = [&](int local_x, int local_y) -> Tile& {
    Position const position(wrap(head_position.x + local_x - Constants::VISION_RADIUS, game_state.width),
                            wrap(head_position.y + local_y - Constants::VISION_RADIUS, game_state.height));
    auto const found = tile_indices.find(position);
    if (found == tile_indices.end())
        throw std::runtime_error("vision is missing expected tile");
    return tiles[found->second];
};

for (int y = 0; y < Constants::VISION_SIZE + 1; y++) {
    auto const line = parse_util::read_data_line();
    if (line.size() != Constants::VISION_SIZE)
        throw std::runtime_error("horizontal edge row requires 7 values");

    for (int x = 0; x < Constants::VISION_SIZE; x++) {
        Edge edge = parse_util::parse_edge(line[x], true);
        if (y > 0)
            tile_at(x, y - 1).edges[2] = edge;
        if (y < Constants::VISION_SIZE)
            tile_at(x, y).edges[0] = edge;
    }
}

for (int y = 0; y < Constants::VISION_SIZE; y++) {
    auto const line = parse_util::read_data_line();
    if (line.size() != Constants::VISION_SIZE + 1)
        throw std::runtime_error("vertical edge row requires 8 values");

    for (int x = 0; x < Constants::VISION_SIZE + 1; x++) {
        Edge edge = parse_util::parse_edge(line[x], false);
        if (x > 0)
            tile_at(x - 1, y).edges[1] = edge;
        if (x < Constants::VISION_SIZE)
            tile_at(x, y).edges[3] = edge;
    }
}

controller.vision = Vision(std::move(tiles), std::move(tile_indices));
return true;

}

// Ends the turn and flushes, which is the one write a turn costs. inline void
end_turn() { std::cout << "ENDTURN" << std::endl; }

} // end namespace unswbc

main.cpp:

#include "helper.hpp"

#include  #include 

int main() { auto [ct, game] = unswbc::init();

// Seed so we get the same random generator every time.
std::mt19937 shuffler(0);

while (unswbc::update(ct, game))
{
    // Step onto the first open neighbouring tile.
    auto const here = ct.get_position();
    auto const* hereTile = ct.get_tile(here);
    bool moved = false;

    auto directions = unswbc::Direction::get_direction_list();
    std::shuffle(directions.begin(), directions.end(), shuffler);

    for (auto const direction : directions)
    {
        if (hereTile && !hereTile->get_edge(direction).is_passable())
        {
            continue;
        }

        auto const* ahead = ct.get_tile(here.add_dir(direction));
        if (ahead && ahead->get_dragon())
        {
            continue;
        }

        ct.output_log("Moving in", direction);
        ct.make_move(direction);
        moved = true;
        break;
    }

    if (!moved)
    {
        ct.make_move(unswbc::Direction::NORTH);
    }
    unswbc::end_turn();
}

}

R59 A game played on a 16 by 16 map. Team A (blue) wins after eliminating all
dragons from team B (orange). Specifications Each team can control up to 64
dragons at a time. Your team will write exactly one program, which each dragon
will execute, running its own copy of your program. A corollary of this is that
individual dragons do not share any program memory with other dragons, and hence
the only way to communicate dragon-to-dragon is via the sonar system.

Each dragon gets approximately 25 milliseconds at most to compute and execute
actions each turn. This is not entirely correct, so for more details about
computational limits for each of your dragons, see the Timeouts section.

Gameplay Your resident games expert notices that the interactions between these
sea dragons are similar to the rules of the retro video game Snake, save for
some differences:

These dragons can spontaneously split in two. Dragons only communicate through
long-distance sonar. A dragon can move multiple times within a turn, though at a
cost. Next Steps You can read about the full rules of the game starting from
Structure. After that, feel free to started with your first bot at Quickstart!
Some more technical information about the engine and turn order starts from IO
Protocol. Once you've submitted your bot to the ladder, see ELO System to
understand rating and matches.



i looked at some replays with opponents. my dragon never splits. also, when my dragons have a signficant advantage in numbers, it may be wise to 'trade' dragons by purposely bumping into the heads of opponent's dragons for both to die.

the bot still loses completely against enemy bots. why? i observed 2 matches. in the first match, it felt like the enemy bot knew exactly what the map was all along, and all their dragons went almost directly towards the pearls. They immediately split and scout out everything. The send a small 2 length dragon into one of my 4 length ones early on to kamikaze. my last dragon dies to a kamikaze that utilises sprint.
In the second match, i versed a lower rated bot. The dragon's of the bot split very regularly, and took all the pearls, filling up the entire map. my longer dragons get completely wiped out by their small dragons, and I lose

i did a match with the updated bot.
my dragons spawn spawn, and just go upwards forever until an enemy or wall, etc. my dragons don't actually go towards pearls it seems. The should be actively targeting pearls in their vision.
While the enemy bot immediately splits off into segments and searches in 4 directions at once, my dragons just go upwards forever.
a strategy a high rated enemy bot use is sprint when there is an abundance of pearls to snatch them before i can.

the bot still lost 0-6 against the top bot.
The top bot always remembered to explore. Even when there was a pearl close, the dragon would still overall go towards an unkown direction. Instead of just going in one direction when there are no pearls in site, the enemy dragons tried to scan the entire map.
The top bot basically split the moment it got 4 until it mapped out the entire map.
the top bot would immediately trade if its dragon is just one shorter than my one. If the dragon is >= 3, it would do it with sprint as well.

more observations:
my bot kept on sprinting to pearls even when there is no enemy nearby. Only do so when an enemy is extremely close.
my bot just kept on collecting pearls in the same area in the first map where there was a whole field of pearls. In the end, since they had to loop around for more pearls, the enemy dragons that explored outside the pov won.
my dragons that are larger than the enemy's should directly avoid their smaller dragons. I observed the enemy doing so.

another observation:
both my dragon and the enemy's dragons often traps our own dragons by having an obstacle to the left, front, and right.
the enemy's dragon prioritize getting dragons to 4 length instead of getting a bunch of 3 length dragons. this is so they can split.

observations:
my bot should aim for pearls after the early exploration stage is over, especially prioritising areas where kamikazes have just happened between large dragons that have lots of pearls.
if there is a 2 length dragon and a 3 length one, the 3 length one should always get the pearl for a split
in one endgame match, my dragons started saving up too early and got kamikazed well before the match reach 500 turns. would it be wise to have one long dragon in the middle of many minions that gather and split?the long dragon would just rotate constantly around the same area.

more observations:
my dragon sometimes does not split when it has 4 length early game. it should ALWAYS split.
my dragons keep going around already explored areas while the enemy quickly goes around the whole map and finds pearls. my dragons should deter from areas that are empty after having collected pearls from, as pearls rarely spawn in the same location. only if there are pearls there it should go.
in one 64x64 large map test, my small minions were simply unable to kill the opponent's long dragons because they just kept on avoiding them. instead of randomly going around, the minions could work together to target the big one by trapping it

observations:
my dragons still sometimes box each other in.
im at a stage where i can't notice any observable strategy changes.
help me implement these macro strategies without running into the time limit.

the board can range from 10x10 to 64x64 inclusive.
one observation against a better opponent is that the moment my dragons drop by a bit, they rapidly trade off their dragons and gain an advantge.
another observation is that my dragons often centralise around a small area when there are pearls there, ignoring the opponent's massive area gain outside, which often corresponds with higher pearl drops and ultimately more dragons.
last observation is that even when low on dragons, my bot trades regardless. with my human intuition, im not sure whether this is good or not, because my dragons often trade and die, leaving all the pearls to opponent's gain

does this version have the macro strategies we talked about before?
observations
in a map where the player spawns with 4 length, the bot just divides and performs an invalid into itself until it dies
in a map where there was a concentrated section of pearls in the middle, the opponent's bot divided optimally so that the daughters would be facing the pearls, while my bot divided un-optimally, facing away from the pearls
one of my dragons that are longer than an opponent's aim for the same pearl, performing a negative trade.
sometimes a dragon in a 2gap area rotates a bunch for a reason i dont know
oftentimes, my longer dragons see  bunch of small enemies covering a larger area and go on a long journey to find pearls while the opponent rapidly multiplies in the large area they had.
the opponent often has multiple smaller dragons taking up a larger area for area control of pearls
sometimes i see a 4 length dragon of my own not split on its turn

what are macro strategies left before i set up the genetic selector and call it a night?
i notice that my dragons are dividing too slowly at the start and losing to other dragons
it might be wise to have some scouts at the start that just wander everywhere and into portals but have a few left behind to collect all the pearls and divide more?help me implement

1. my bot should always go into portals when it finds one, but if it isn't good then the other dragons wont go in. 99% of the maps have more things located beyond the poratls such as pearls
2. my bot doesn't do well when the kelp is arranged as a 1 tile wide maze. they crash and die quickly. 
3. my bot always runs into the wall if there is one just on the other side of the tile as the output portal. 
4. my dragons like to circle around the same areas doing nothing. they should always be advancing and exploring, trying to take as much area as possible and constantly developing out. 
5. i think the dragons should always split when it reaches 4, until the round is >450


1. my bot still doesn't advance and explore enough. maybe leave at most 1 dragon behind for every 7x7 tiles to keep watch, but all other dragons have the sole purpose of advancing
2. my dragons self kill when coming out of portals by going backwards into their own head, even when there is no wall directly in front of them.

1. some smaller dragons aren't killing enemy big dragons for the sake of exploration. they should always kill if the dragon is four or more, 3 is situational, at the start yes, when low population no. 
2. my dragons shouldn't be trying to walk across every tile, they should be trying to map out all the 7x7 areas available, with at most 1 dragon every few povs for pearl collecting. 
3. my dragons should somewhat be trying to reach the ends of the map, if i spawn on the left, aim for the right, if i spawn in the middle, aim for the other middle, if i spawn in the corner, aim for the other corner, because the maps are always symmetrical. 

looking good, my bot is winning much more matches now.

1.  my bot often goes into portals and into a small enclosed area full of
    pearls, while good bots take advantage of this and multiply quickly, my bot
    is unable to coordinate well and swarms of dragons sent inside die from
    cramming, all while the opponent takes control of the entire map. the
    solution is to send in just one dragon if the entire enclosed area is
    winthin field of view, and let that one dragon divide intelligently with the
    minions quickly exiting the portal in an orderly manner, without trying to
    collect pearls, and letting the farming dragon stay there to divide.
2.  in endgame scenarios, i could have a snake game strategy, where my dragon
    coils into the most optimal, repeating loop that just does the same thing
    indefinitely. add a variable for this in case of genetic optimisation
3.  small dragons at the start of battle still scout multiple at once int he
    same direction. especially on maps where the opponent's location is
    apparent, send more to that side. needs variable for genetic opmitisation.

1. my bot fails to expand quick enough, often lingering around the start instead of going directly into enemey territory. 
2. my bot fails to navigate 1 tile wide mazes with important portals (this is VERY important)
3. sometimes my bot goes into enemey territory but there is nothing to take there and the pearls were below all along, leading to a massive lead for the opponent and a loss.

there are still dragons lingering around at the spawn, for example, in a longer map with both players spawning at the two ends left and right, I still see dragons lingering around the spawn instead of going straight to the middle, especially since the dragons can see a 7x7 vision  of walls at the start.
new update for sonar

dragons should prioritize area occupied , since pearls spawn all across the map.

help me make my bot indestructible, my dragons should not move mindlessly over the same areas or stupidly crash into walls. their main goal is to be greedy, to expand as much as possible and to collect pearls and divide as much as possible.

1. entering a portal from another way can spawn in the opposite direction of a maze, which leads to more area. dragons shouldnt always avoid going back into portals unconditionally. in one map, my dragons aoivded the portal and always crashed into  the wall, eliminating all the dragons by itself
2. small dragons should work together to trap their big dragons and kill them during the endgame
3. on a massive map where dragons cant really communicate to each other, its better to save up on long dragons early, since their scouts cant find them anyway. 
4. if an enemy takes control of a large area of space, it is good to get small dragons (2 or 3)to attempt to bomb and break through the enemy and take control of that space for ourselves. 
5. the moment i have a significantly greater amount of dragons than the enemy, the bot could try to trap and bomb the enemy and exponentially decrease their pearl collecting ability. 
6. should always try go into portals especially at the start of the game, but make sure not to cram inside the portal or go in even if the portal is bad and leads straight to a trap

1. the dragons should make sure they absolutely do not entire spaces where they are guanrenteed to die, taking into consideration the fact they they will grow when eating pearls inside that space. 
2. the dragons should split more especially at the start, immediately when they reach length 4. they should unconditionally split until around round 400 at least. 
3. the dragons still often crash into walls. 

expansion is important, but dragons should still eat pearls that it pass by while still going in the overally same direction.
dragons still cant navigate correctly inside of portals, and especially when there are a whole jumble of portals next to each other, they get confused, and eventually bump into walls or each other until all dragons are dead. there needs to be a protocol to let all dragons know where the exit portal is and allow them to leave to explore more.
in massive 64x64 open maps, it is often the longest (largest) dragon that wins. Instead of having multiple long dragons trying not to die, just have around 5 long dragons protected by many many length 2 minions that target and kill opponent dragons while protecting our own big dragons.

the titans shouldn't be assigned at the start, but assigned randomly at the end to the longest dragons, and they shouldn't be dying.
remember, until round 400, there shouldn't be a single dragon that is above or equal to length 4 and not splitted.
when my bot has a large pearl advantage, it should try to bombard and quickly invade the enemy and take more territory.
basically my dragons should expand and conquer as quick as possible the entire length of the game, until the round > 400

my bot still struggles in complex maze maps wixed with multiple portals, how would i fix that? my dragons often still crash into walls or split badly.
i see top bots use a technique where longer dragons that are going into a 1 way tunnel split into a long dragon and a length 2 dragon, with the longer dragon going back out and the 2 length dragon sacrificed to the wall. this lets them claim good pearl amounts.
i the completely isolated maps, top bots don't have multiple titan dragons, just one. my bot currently doesnt do that.

1. in a maze of portals, my dragons aren't sensitive to the other side of the portal, and often crash straight into another dragon on the other side. 
2. my dragons simply don't make the longest surviving dragon in massive 64x64 maps whereas my opponents do. help me solve this. 
3. in maps where players dont ever meet, or in extremely safe areas, it is probably better to just have one massive dragon collect pearls all on its own while the other small dragons do their own thing. 
4. my dragons need to be more willing to explore and go into portals, many times there are lots of pearls there. 
5. my length 4-5 dragons at the start of the game sometimes just don't divide and quickly lose footiing and therefore lose the match. 
6. my dragons don't prioritise important areas enough, pearls dont spawn evenly across the map, but i still have a bunch of dragons scouting at nothing in the back when they should be all swarming to the areas with the most pearls spawning. 
7. small dragons should always trade for big enemy ones, especially when there are teammates near to collect the dropped pearls

the emporer dragon situation should only be used in isolated maps where the emporer is absolutely safe. in a test run just then, the emporer dragon just died with not enough scouts.
dragons should always split when before at least round 400.
the dragons still wander around areas with no pearls
the dragons shouldnt be too afraid of enemy dragons

in one match where i was about to win, the emperor dragon just rammed into itself and died.
my draons still aren't going into portals
small holes with pearls inside that the dragon calculates as lethal are actually survivable if the dragons utilise the splitting technique
dragons should somewhat be trying to reach the center of the map at the very start, but i dont really know. oftentimes in small maps my dragons just start scouting in the wrong direction while the enemy does the right direction, and lose to occupation area.
the map should be kind of mapped out so that no silly head to head accidents happen in 1 block wide mazes.



1. in portal heavy maps, my dragons often just bump into each other and die without the enemy doing anything
2. my longest dragon just died again in a test match by cornering itself into a wall and touching the wall. 
3. on a specific map with pearls in the center and a landscape ratio, with teams spawning on both shorter ends, my bot always loses because it does not reach the middle fast enough, it always scans the surrounding first but its already too late. this seems more like a map issue than not having a robust bot. what should be done about this?

4. my emperor dragon goes directly into a one block wall and dies by trapping itself.
even non emporer long dragons like to just go into itself and die
in a maze map towards the end my dragons just sacrifice themselves even though the emperor dragon cant reach them. in these types of maze maps where reaching the enemy or vice versa is hard,
one minion could have destroyed the opponent's longest dragon but didn't, causing my bot to lose the match.
somehow the bot before your last changes did better than the new one. maybe follow the example of the old one and fix the problems?


1. it seems like it is too risky to sacrifice dragons for an emperor dragon, oftentimes it dies and i just lose from that. maybe only do that if they vastly outnumber me, the rounds are nearing 500 and it is the only risky way for me to win. that is for normal maps. for enclosed and player separated maps, the sacrifices should always happen IF they are next to the dragon. .what do you think?
2. 

1. in one battle, my longest dragon still managed to ram into itself and die. this is very important and NEEDS to be fixed. 
2. my small dragons are too afraid of enemy dragons when they should be conquering area and pearls, this is seen clearly in the small and big maps where area control for pearls is key. in the big maps i simply do not have enough area control because my small dragons stick too close together and dont spread out enough, or are too afraid. 
3. the bombardment strategy should only be used when i have a SIGNIFICANT advantage. 
4. in one specific map, my dragons find a pearl cluster in the middle of a grid of portals, and just cycle around the portals killing each other while the enemy takes control of the entire map. top bots use the middle cluster to their advantage instead of just killing themselves, by collecting pearls without dying and then safely going out of the grid walls and taking over the rest of the map. 
5. no matter what, my dragons shouldn't just kill themselves and end up with an elimination in isolated maze maps

1. small dragons should still kamikaze if the other dragon is much longer or could split, for example 2 vs 4 length 
2. on non-isolated maps, my dragons should unconditionally split when reaching length 4 to utterly overwhelm the opponent and deny them of havign a long dragon at all. would this work? the thinking and teamwork required for the small dragons would have to be very good. 
3. on non isolated maps, my dragons simply dont take area and pearls as fast as the opponent. the opponent's dragons go in one overall direction while collecting some pearls along the way, making sure the area control is prioritised. because once the area is taken and full of dragon sides, it is hard to take back. 
4. in the map with a grid of portals in the middle surrounded by walls, my dragons should still go into the different portals and explore, its just they have to maintain outside control at the same time, so maybe only sne din one or two dragons. goal of the game is to starve the opponent of pearls, and you do that by taking all the areas where pearls spawn, in some maps this is inside the mazes or portal jumbles, in other maps it is the entire map, and in some small maps its just in the middle and in veins.

one strategy used by top teams to evade death in long dragons is to split into a length 2 dragon and a n-2 dragon when there is an unavoidable obstacle or targeted assassination in the way

1. my dragons shouldn't be scared of portals, and they need to navigate well within mazes with the strategies we talked about before
2. my dragons should still use the kamikaze technique on isolated maps and aim for a long dragon
3. the infinite split technique simply doesnt work on the open maps because there is a max of 64 dragons and the opponent has 64 longer dragons that take up much more area. 
4. my dragons need to effectively organise themselves, i mean that they should be multitasking and splitting roles instead of just aiming for one thing at a time. for example, in a small map, my dragons all went for some pearls with no enemy nearby when that could have been just done by one dragon. 

this is so frustrating, my dragons always lose becuase of some strategy that i can easily see.

based on everything we have talked about, can you come up with an innovative solution to he game itself? Basically, we want human like intelligence played from my bot, within the maximum runtime of 25ms. for all the weights, they should be scaled depending on what the bot sees from the map,  sot hat the bot is adaptable. what strategies do you think? the bot should be adaptive and not be completely map specific, so that even if there was a very bizarre map it would work. maybe implement more macro and micro balance with global 'birds-eye-view' strategy and intelligence?


fix autonomous studio not fetching battles correctly, switch model from ollama to a headless claude install in the terminal, make sure to make it efficient and not exhaust too much credits. autonomous studio basically tries to queue matches against top leaderboard bots in unranked mode from battlecode, then intercepts the match data (my bot moves, opponent's moves, etc) and feeds it to a claude instance to automatically improve my bot based on my mistakes and the opponent's strategies. There is no need for the AI sandbox, the claude should have access to the entire folder. mostly it would improve and strategies and core dividing algorithms to not cause losses, etc. 

after 6 iterations, my bot has barely improved against top players at all. 

anything that can be done or optimised about this? is my claude not implementing the right fixes? 

do optimisations to the script to make it more efficient. for example, the absolute 20 minute timer is a big obstacle. and the fixes provided by claude need to work


claude shouldn't just parameter tune but introduce and copy strategies and optimisatios to the main code itself.

i think the opponents i verse are too highly rated and it is hard for claude to get any useful information. how about selecting some opponents within 50 elo in front of me?
claude should be able to make map specific changes as well, but of course they just be map specific strategies and not affect the all-purpose bot.、

instead of waiting to fit 11 games inside the hourly limit, just play some of the 11 games that are the most critical and refine the strategies made. 
what if during the time waiting for hourly allowance it runs genetic optimisations against itself?

You are tasked with refactoring and optimizing `autonomous_studio.py` to improve cycle speed, reduce token spend, prevent redundant network calls, and make bot verification more robust.

Follow this checklist step-by-step. Do not break existing functionality or change the external behavior of tools in `tools/`. Verify syntax and runs after editing.

---

### Phase 1: Network & Polling Efficiency

- [ ] **1.1. Eliminate Redundant Match Fetches in `harvest()`**
  - **Issue**: `harvest()` calls `api.get(f"/battles/{gid}")` for every game, even though `d` (from `details[bid]`) already contains most match metadata.
  - **Task**: Inspect the payload structure of `details[bid]` from `wait_for()`. Reuse `d["match"]` or the game object directly if `teamAId` and `teamBId` are present. Only fall back to `api.get(f"/battles/{gid}")` if critical match fields are absent.

- [ ] **1.2. Dynamic Polling with Exponential Backoff in `wait_for()`**
  - **Issue**: A rigid 20s sleep creates latency when games finish quickly and wastes evolution cycles.
  - **Task**: Implement adaptive polling:
    - Start with a 5-second poll interval.
    - Increment by 3–5 seconds on each poll up to a max cap of 20 seconds.
    - If `EVOLVER` is enabled, replace `EVOLVER.step()` with `EVOLVER.run_until(time.time() + current_interval)` to make full use of dynamic wait windows.

---

### Phase 2: Fast-Fail & Simulator Speedups

- [ ] **2.1. Add a Dedicated Early Compilation Check**
  - **Issue**: If Claude generates broken C++ syntax, `isolation_check()` currently spins up parallel threads before catching the build failure.
  - **Task**:
    - Add a helper function `verify_compiles(bot_dir) -> (bool, str)`.
    - Run a single lightweight headless build/run (e.g., `unswbc run --no-replay maps/default_small.map bot_dir bot_dir` with a short 60s timeout) immediately after Claude finishes editing.
    - If it fails, restore baseline immediately, log the compiler stderr, append to `NOTES.md`, and return early without running isolation or gate suites.

- [ ] **2.2. Short-Circuit and Target Scope in `isolation_check()`**
  - **Issue**: Running 2 seeds across all maps for both old and new bots is excessively slow ($4 \times N_{\text{maps}}$ local games).
  - **Task**:
    - Parse `read_scope()` *before* running `isolation_check(baseline, a, scope)`.
    - If `scope` is defined (`maps: mapA, mapB`):
      - Test all target maps in `scope`.
      - Pick an un-targeted control sample of 2 random maps (not all maps) to verify isolation.
    - **Early Exit / Fail-Fast**: If running in batches and an unexpected map shows behavioral divergence (`affected - scope`), stop queueing/evaluating remaining maps immediately and flag the violation.

---

### Phase 3: Token Budget & Prompt Optimization

- [ ] **3.1. Deduplicate & Cap Injected Replay Digests**
  - **Issue**: Passing all losing digests floods the prompt context with 40k–80k tokens, inflating multi-turn chat costs.
  - **Task**:
    - In `cycle()`, when selecting digests for `PROMPT`:
      - Sort losing/drawing games by severity (e.g., lowest margin first, then losses before draws).
      - Take at most **top 4-5 representative digests**.
      - If games were omitted, append a 1-line note: `"[X additional game digests omitted for brevity; see report.md for full logs]"`
    - Add a CLI flag `--max-digests` (default: `5`).

- [ ] **3.2. Adjust Sensible Defaults for Claude Runs**
  - **Task**:
    - Change `--max-turns` default from `80` to `40`. (40 turns is more than sufficient for a single tactical change; 80 risks expensive runaway loops).

---

### Phase 4: Gate Robustness

- [ ] **4.1. Mirror-Match Awareness in `gate()`**
  - **Issue**: Map asymmetry can bias single-game outcomes against the candidate bot.
  - **Task**:
    - Verify how `tools/eval_maps.py` handles side swapping. Ensure `--gate-games` evaluates equal games as Player A and Player B, or pass arguments ensuring both sides are tested symmetrically for each map/seed.

---

### Phase 5: Verification & Sanity Checks

- [ ] **5.1. Test Dry Run**
  - Run `python3 autonomous_studio.py --once --no-claude` and confirm:
    - Map syncing still works.
    - Polling backoff behaves properly.
    - Replay harvesting does not trigger redundant API round-trips.
- [ ] **5.2. Test Rejection & Compilation Gate**
  - Introduce an intentional syntax error in `my_bot/main.cpp` and confirm `verify_compiles` rejects it within seconds before attempting `isolation_check`.
     
You are tasked with upgrading `autonomous_studio.py` to prevent progress flattening, revert thrashing, and baseline drift during long unattended runs (12+ hours).

Implement the following 4 architectural upgrades directly into `autonomous_studio.py` and its prompt templates. Keep all edits minimal, robust, and backwards-compatible.

---

### Step 1: Implement the "Idea Graveyard" (Anti-Thrashing Memory)

**Problem**: Claude often re-attempts variations of tactics that were already tested, failed on the server, and got reverted.
**Solution**: Maintain a structured `studio_runs/GRAVEYARD.md` that records reverted changes and injects banned concepts into future prompts.

1. **Record on Revert**:
   - In `evaluate_pending()`, when `reverted == True`, append a structured entry to `os.path.join(RUNS, "GRAVEYARD.md")`:
     ```markdown
     - [CYCLE {cycle}] CONCEPT: {short description of what was attempted}
       OUTCOME: Reverted (score {bs} -> {as_}, margin {bm} -> {am})
       FAILURE LESSON: Local self-play passed, but lost on ladder vs {opponent}. Do not re-implement this tactical variant without addressing server death causes.
     ```
2. **Inject into Prompt**:
   - In `cycle()`, read the last 5 entries from `GRAVEYARD.md`.
   - Add a new section to `PROMPT`:
     ```text
     ## Graveyard (Banned Tactics - DO NOT REPEAT)
     These recent concepts failed server evaluation and were rolled back:
     {graveyard_entries}
     Do NOT propose tactical variants of the above ideas unless you explicitly solve the stated failure mode.
     ```

---

### Step 2: Implement "Anchor League Gating" (Prevent Intransitive Drift)

**Problem**: Gating candidate bots solely against `baseline` (the immediate ancestor) causes rock-paper-scissors drift: the new bot beats the baseline, but quietly regresses against the broader meta.
**Solution**: Gate against both the immediate baseline AND a persistent historical "Anchor Bot".

1. **Anchor Management**:
   - Create an anchors directory: `os.path.join(RUNS, "anchors")`.
   - On startup, if no anchor exists, snapshot the current `my_bot/` as `anchors/anchor_v1`.
   - Whenever a bot is accepted on the server with a clear win rate (e.g. net positive margin and $\ge 50\%$ wins), snapshot it as the new latest anchor: `anchors/anchor_v{cycle}`. Keep at most the 3 latest anchors.
2. **Update `gate()`**:
   - First, run the normal regression check against `baseline`.
   - If that passes, pick the latest anchor from `RUNS/anchors/` (if it differs from baseline) and run a fast 2-map sanity check:
     `python3 tools/eval_maps.py BOT_DIR latest_anchor -n 1 -m default_small,stronghold`
   - If the candidate bot loses both games cleanly to the historical anchor, **REJECT** the candidate with: `REJECTED: regressed against historical anchor {anchor_name}`.

---

### Step 3: Implement "Escalation Mode" (Break the Architectural Ceiling)

**Problem**: After 3–4 cycles of micro-heuristic tweaking, Claude hits a ceiling. It keeps adding minor `if/else` checks to `main.cpp` that fail to move ladder ELO.
**Solution**: Detect stagnation and escalate the prompt from "bugfix mode" to "architectural overhaul mode".

1. **Track Stagnation in `state.json`**:
   - Add `consecutive_reverts` to `load_state()`.
   - If a change is accepted by the server: reset `st["consecutive_reverts"] = 0`.
   - If a change is reverted (or rejected by gate 2 times in a row): increment `st["consecutive_reverts"] += 1`.
2. **Escalate Prompt when `consecutive_reverts >= 3`**:
   - If `st["consecutive_reverts"] >= 3`, append an `## ESCALATION DIRECTIVE` to the top of `PROMPT`:
     ```text
     ================================================================================
     CRITICAL ALERT: Tactical micro-patches have stalled (3+ consecutive reverts).
     You are FORBIDDEN from adding minor heuristic tweaks or simple if/else condition checks.
     You MUST implement ONE of the following fundamental algorithmic upgrades:
       1. VORONOI / TERRITORY PARTITIONING: Multi-source BFS from all snake heads to calculate guaranteed cell control and steer toward safe territory.
       2. FLOOD-FILL TRAP DETECTOR: Check if the chamber size ahead is strictly smaller than dragon length; path around bottlenecks.
       3. 2-PLY MINIMAX / LOOKAHEAD: For adjacent head encounters, simulate all 4 legal enemy moves to guarantee a non-losing collision outcome before stepping.
       4. GLOBAL FLOW-FIELD / HEATMAP: Replace repeated point BFS with a single Dijkstra flow field updated each turn.
     Declare which major system you are building in your summary.
     ================================================================================
     ```

---

### Step 4: Shorten Focus Cycles & Diversify Opponents

**Problem**: Spending 3+ cycles on one opponent causes Claude to overfit to that specific bot’s idiosyncrasies.
**Solution**:
1. Change the default `--focus` argument from `3` to `2` (Cycle 1: scrim & propose change; Cycle 2: evaluate & rotate immediately).
2. In `choose_focus()`, if the current focus opponent caused 2 reverts in a row, force an early rotation even if `cycles < a.focus`.

---

### Verification
Once implemented:
1. Verify `python3 autonomous_studio.py --help` shows the updated `--focus` default of `2`.
2. Inspect `evaluate_pending()` to confirm that a simulated revert writes cleanly to `studio_runs/GRAVEYARD.md`.
3. Check `load_state()` and `save_state()` to ensure `consecutive_reverts` persists cleanly across reboots.
4. Verify that `gate()` does not fail if `RUNS/anchors/` contains no anchors yet on cycle 1.
