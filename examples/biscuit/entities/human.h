#ifndef BF_HUMAN_H
#define BF_HUMAN_H

/*
 * Player — the on-foot avatar.
 *
 * Same shape as CarBody: a plain struct with plain functions, Player_*Verb
 * method naming rather than a MonoBehaviour, and Player_FixedUpdate for the
 * same reason — it is called from bf_tick's fixed sub-step loop with a constant
 * dt, which is Unity's FixedUpdate contract, not a per-frame Update. Fields are public and the debug
 * overlay binds the ones worth watching by address (see entities/car.h for the
 * [SerializeField] analogue without reflection).
 *
 * AABB against platforms (floors on). Hidden while seated in the car; while
 * hidden it is carried by CarBody rather than stepped on its own.
 */

typedef struct Player {
    float x, y, vx, vy;
    float w, h;
    int hidden, facing, grounded, wall;
    float hp, max_hp;
    float lock;
} Player;


struct PhysWorld;
struct CarBody;

void Player_Init(Player *h);
void Player_FixedUpdate(Player *h, const struct CarBody *car, struct PhysWorld *world,
                int move, float dt);
int  Player_TryJump(Player *h); /* 1 if jumped */
void Player_TakeDamage(Player *h, float dmg);
void Player_SetHidden(Player *h, int hide);

#endif
