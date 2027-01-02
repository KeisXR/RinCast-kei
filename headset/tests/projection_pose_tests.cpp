#include "xr/projection_pose.h"

#include <cstdlib>
#include <limits>

using namespace rv;

int main() {
    // A slightly non-unit quaternion changes both view inversion and layer validation.
    const Quat rotation = Quat::Yaw(1.25f);
    Pose eye{{0, rotation.y * 1.00001f, 0, rotation.w * 1.00001f}, {0.03f, 1.6f, 0.2f}};
    if (!PrepareProjectionPose(eye)) return EXIT_FAILURE;
    const Vec3 keyboard{0.2f, 1.2f, -0.6f};
    const Vec3 local = eye.Inverse().Transform(keyboard);
    if (Length(eye.Transform(local) - keyboard) > 1e-6f ||
        Length(eye.Forward() - rotation.Rotate({0, 0, -1})) > 1e-6f) return EXIT_FAILURE;

    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (Pose bad : {Pose{{0, 0, 0, 0}, {}}, Pose{{0, 0, 0, 0.01f}, {}},
                     Pose{{1e30f, 0, 0, 1}, {}}, Pose{{nan, 0, 0, 1}, {}},
                     Pose{{0, inf, 0, 1}, {}}, Pose{{}, {0, nan, 0}}, Pose{{}, {inf, 0, 0}}}) {
        if (PrepareProjectionPose(bad)) return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
