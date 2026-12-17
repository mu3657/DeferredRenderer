-- A reusable floating/turntable behavior. Stop restores the editor snapshot.
return {
    properties = {
        spin_degrees = { type = "number", default = 30, min = -180, max = 180 },
        amplitude = { type = "number", default = 0.16, min = 0, max = 5 },
        speed = { type = "number", default = 1.047, min = 0, max = 10 },
        phase_degrees = { type = "number", default = 0, min = -360, max = 360 }
    },
    on_create = function(self)
        self.state.origin = self.node.transform:get_local_position()
        self.state.time = 0
    end,
    on_update = function(self, dt)
        local p, s = self.properties, self.state
        s.time = s.time + dt
        local phase = math.rad(p.phase_degrees)
        self.node.transform:set_local_position({
            x = s.origin.x,
            y = s.origin.y + p.amplitude * (math.sin(s.time * p.speed + phase) - math.sin(phase)),
            z = s.origin.z
        })
        self.node.transform:rotate_local_y_radians(math.rad(p.spin_degrees) * dt)
    end
}
