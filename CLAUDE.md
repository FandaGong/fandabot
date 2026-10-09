EXPLORE THE ENTIRE MAP, EVEN IF ON OPPONENT’S SIDE, FIRST TO A PEARL FIELD ESSENTIAL KEEPS IT 
NAVIGATE WELL, DONT BUMP INTO OR TRAP EACH OTHER
TRADE WELL, BE AGGRESSIVE
QUEEN NEEDS TO NOT DIE
QUEEN/CHAMPION NEEDS TO BE LONG

1. Game Structure & Scoring
Rounds & Turns: Matches last up to 500 rounds. In each round, every living dragon takes a turn in ascending order of dragon ID.
Process Model: Each dragon runs as an independent OS process with ~25 ms execution time per turn. There is zero shared memory; dragons cannot communicate via variables.
Win Conditions:
Elimination: If all dragons on a team die, the game ends immediately. Sole survivor wins. (Mutual wipeout = Draw).
Tiebreak #1 (Round 500): Team with the single longest living dragon wins.
Tiebreak #2: Team with the highest total combined length across all dragons wins.
Tiebreak #3: Draw.

2. Map Topology & Vision
Dimensions: 10×10 to 64×64 grid; (0,0) is top-left, X increases East, Y increases South.
Torus Geometry (Wrap-Around): Moving past the East/South/West/North borders seamlessly wraps to the opposite edge. There are no outer walls.
Edges, Not Tiles:
Barriers are attached to edges between tiles, not the tiles themselves.
Kelp: An impassable edge. Crossing it results in instant death.
Portals: Paired, double-sided wormhole edges. Stepping through emerges from the opposite side of the partner portal.
Guaranteed Symmetry: Maps are strictly symmetric via vertical reflection, horizontal reflection, or 180° rotation.
Fog of War (Vision):
Each dragon only sees a 7×7 window (49 tiles, Chebyshev distance ≤3) centered on its head.
Vision wraps across map borders, but does not penetrate portals.

3. Movement, Collisions & Death
Standard Movement: 1 cardinal tile (N, E, S, W) per turn. Head advances; body follows.
Collision Rules (Immediate Death):
Kelp Edge: Attempting to cross kelp.
Body Collision: Moving into any body segment of yourself, a teammate, or an enemy (including your own tail).
Head-to-Head Collision: Moving into a tile containing any other dragon's head causes both dragons to die instantly, regardless of length or team.
No Valid Action / Crash: Crashing, timing out without an action, or issuing an illegal command is treated as suicide.

4. Sprinting
Multi-Step Burst: A dragon can move multiple steps in a single turn using ct.make_moves({DIR, DIR, ...}).
Cost: Moving x steps in one turn costs x−1length segments from the tail.
Per-Step Resolution: Collision checks and pearl pickups happen at every individual step.
Over-sprinting: A dragon that requests more steps than its length can pay for executes the payable steps and dies on the unpaid step.

5. Splitting
Action: ct.do_split(child_size) creates a new dragon from the parent's rear segments.
Constraints:
Child length ≥2.
Parent remaining length ≥2 (requires total length ≥4).
Team count<64
living dragons (requesting a split at ≥64 kills the parent).
Child Orientation & Turn Order:
The child is formed from the parent's rear segments in reverse order.
The parent's old tail becomes the child's head, facing away from the parent.
The child receives the next available dragon ID and takes its first action later in the same round.

6. Pearl Dynamics
Growth: Moving onto a pearl consumes it. The dragon's length increases by 1, and its tail does not advance on that turn.
Spawning Rules:
Each tile has a countdown (pearl_time). When it hits 0, it attempts to spawn a pearl and resets to a random interval.
Spawn Failure: If a dragon segment or existing pearl occupies the tile when the timer hits 0, the spawn fails and the pearl is lost.
Death Drops: When a dragon of length L dies, every second segment from the head crystallizes into pearls, dropping ⌈L/2⌉ pearls.

7. Sonar System (Comms & Radar)
Transmission: A dragon can cast up to 4 sonar pings (N, E, S, W) per turn, sending an unsigned 32-bit integer.
Propagation:
Beams travel in a straight line, wrap across map borders, and pass through portals.
Stop upon hitting kelp or any dragon body/head (or afterWidth+Heighttiles).
Total Internal Refraction: Firing a sonar into your own body causes it to travel down the spine and exit through your tail, pointing in the direction your tail is facing.
Reception: Delivered at the start of the recipient's next turn. Can be intercepted by allies or enemies with no sender ID attached.
Echoes: The sender receives categorical counts of what its beams struck on the following turn (kelp, ally, ally_head, enemy, enemy_head).


The ✨ Slay Queen✨  Update
After reviewing expedition data, it turns out that not all dragons are equal - some dragons are queens!

  
Dragons with id 0 and 1 are the queens of their respective teams.
After 500 rounds, the team with the longer queen wins (dead queen = length 0).
Tie: longest dragon wins.
Still a tie: total dragon length wins.

Additionally, dragons seem to be much more energy efficient than previously believed. 

Before, each dragon gets 1 free move before 'sprinting' consumes a dragon's length.
It turns out that each dragon can move ceil(length / 4) times for free, before 'sprinting' consumes a dragon's length!

One smells blood in the depths of the ocean floor...

ELO changes
We have reset all ratings as we migrate to a new elo system! Learn more by reading our docs
This ELO system essentially differentiates your bot's strength on each map, and is significantly more predictive than the previous system
Furthermore, we implemented continuous autoscrims; where each team will get 3 matches over the course of an hour.