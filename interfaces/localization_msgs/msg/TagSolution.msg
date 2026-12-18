std_msgs/Header header

# Name of the parent frame (normally map)
string parent_frame_id

# id of the detected tags in the solution
uint16[] detected_tags

# Pose of the sensor in the map frame
geometry_msgs/Pose pose

# Covariance of pose, row-major, ordered x, y, z, rotation about the field's X, Y, Z axes (as in
# geometry_msgs/PoseWithCovariance). covariance[0] is -1 when it is unknown.
float64[36] covariance
