#ifndef BF_CAR_H
#define BF_CAR_H

/*
 * CarBody + CarWheel — the drivable entity.
 *
 * Reading: CarBody is the entity, CarWheel its sub-parts, and the CarBody_*Verb
 * naming mirrors a Unity MonoBehaviour's methods (CarBody.FixedUpdate,
 * CarBody.TakeDamage). It is still a plain struct plus plain functions: no
 * vtable, no per-entity dispatch, no MonoBehaviour base (principles.txt CORE
 * IDEA 2; components.txt boundary: DATA + EXPLICIT TABLES, never OBJECTS +
 * VIRTUAL DISPATCH).
 *
 * FixedUpdate, not Step, and not Update: bf_tick() calls this in a fixed
 * sub-step loop (n = dt / APP_FIXED_DT, clamped to APP_MAX_SUBSTEPS, each call
 * receiving sdt = dt / n). That is Unity's FixedUpdate contract — a
 * constant-dt tick, possibly several per frame — and calling it Step or Update
 * would hide which dt the function actually gets.
 *
 * SERIALIZED FIELDS — the [SerializeField] analogue, without reflection:
 *   every field of CarBody/CarWheel is public and addressable, and the debug
 *   overlay binds the ones worth watching BY ADDRESS, once, at startup:
 *       ame_debug_watch("car_x", &g_w_car_x);   // app.c, hand-registered
 *   That is the whole serialization story. There are no attributes because there
 *   is no reflection; a field is "serialized" because app code registers its
 *   address, and every registration is visible in one place.
 *
 * CarBody is an AABB (walls/ceiling only). CarWheel is a circle on a
 * spring-damper strut. No Box2D.
 */

#define BODY_W      1.70f
#define BODY_H      0.95f
#define WHEEL_R     0.32f
#define AXLE_B      (-0.42f)
#define AXLE_F      (0.58f)
#define REST_LEN    0.52f
#define SUSP_MIN    0.30f
#define SUSP_MAX    0.88f
#define SUSP_K      220.0f
#define SUSP_D      16.0f
#define BODY_MASS   3.6f
#define WHEEL_MASS  0.48f
#define BODY_I      1.55f
#define MOTOR_F     11.0f
#define MOTOR_W     24.0f
#define GYRO        12.0f
#define GRAV        (-32.0f)

enum { N_W = 2 };

typedef struct CarBody {
    float x, y, vx, vy;
    float a, omega;
    float w, h;
    float mass, I;
    float hp, max_hp;
    float fuel, max_fuel;
} CarBody;

typedef struct CarWheel {
    float lx;           /* body-space axle x */
    float x, y, vx, vy;
    float r, mass;
    float spin, spin_vel;
    int   grounded;
    float nx, ny;
} CarWheel;


struct PhysWorld;

void CarBody_Init(CarBody *c, CarWheel *wheels);
void CarBody_SeatWheels(CarBody *c, CarWheel *wheels);
void CarBody_FixedUpdate(CarBody *c, CarWheel *wheels, struct PhysWorld *world,
              int driving, int accel, int yaw, int boost, float dt);
void CarBody_TakeDamage(CarBody *c, float dmg);
void CarBody_Refuel(CarBody *c, float amount);
int  CarBody_TryHop(CarBody *c, CarWheel *wheels);

#endif
