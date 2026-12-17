-- Bounded oscillation avoids accumulated rotation drift. The delta applies to
-- the original matrix, preserving its scale and any authored tilt.
return {
    properties = {
        swing_degrees = { type = "number", default = 50, min = 0, max = 100 },
        speed = { type = "number", default = 0.524, min = 0, max = 5 },
        travel = { type = "number", default = 0.6, min = 0, max = 5 },
        phase_degrees = { type = "number", default = 0, min = -360, max = 360 }
    },
    on_create = function(self)
        self.state.origin = self.node.transform:get_local_position()
        self.state.time = 0
        self.state.angle = 0
    end,
    on_update = function(self, dt)
        local p, s = self.properties, self.state
        s.time = s.time + dt
        local wave = math.sin(s.time * p.speed + math.rad(p.phase_degrees))
        local angle = math.rad(p.swing_degrees) * wave
        self.node.transform:rotate_local_y_radians(angle - s.angle)
        s.angle = angle
        self.node.transform:set_local_position({ x = s.origin.x + p.travel * wave,
            y = s.origin.y, z = s.origin.z })
    end
}
