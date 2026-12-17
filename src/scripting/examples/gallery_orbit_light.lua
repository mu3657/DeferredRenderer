-- Attach to an existing point light. All positions are local; use a root light
-- when the optional marker has a different parent. No renderer internals needed.
local function animate(self)
    local p, s = self.properties, self.state
    local angle = s.time * p.speed + math.rad(p.phase_degrees)
    local position = {
        x = p.center.x + math.cos(angle) * p.radius,
        y = p.center.y + math.sin(angle * 2) * p.height_variation,
        z = p.center.z + math.sin(angle) * p.radius
    }
    self.node.transform:set_local_position(position)
    if s.marker and s.marker:is_valid() then
        s.marker.transform:set_local_position(position)
    end
    local blend = 0.5 + 0.5 * math.sin(s.time * p.color_speed)
    self.node.light:set_color({
        x = p.color_a.x + (p.color_b.x - p.color_a.x) * blend,
        y = p.color_a.y + (p.color_b.y - p.color_a.y) * blend,
        z = p.color_a.z + (p.color_b.z - p.color_a.z) * blend
    })
    self.node.light:set_intensity(p.intensity * (1 + p.pulse * math.sin(angle * 2)))
    self.node.light:set_range(p.range)
end

return {
    properties = {
        center = { type = "vec3", default = { x = 0, y = 2.6, z = 0 } },
        radius = { type = "number", default = 2.4, min = 0, max = 30 },
        height_variation = { type = "number", default = 0.3, min = 0, max = 10 },
        speed = { type = "number", default = 0.524, min = -5, max = 5 },
        phase_degrees = { type = "number", default = 0, min = -360, max = 360 },
        intensity = { type = "number", default = 28, min = 0, max = 1000 },
        range = { type = "number", default = 8, min = 0.1, max = 100 },
        pulse = { type = "number", default = 0.18, min = 0, max = 1 },
        color_speed = { type = "number", default = 0.524, min = 0, max = 5 },
        color_a = { type = "vec3", default = { x = 1, y = 0.32, z = 0.08 } },
        color_b = { type = "vec3", default = { x = 1, y = 0.72, z = 0.28 } },
        marker_name = { type = "string", default = "" }
    },
    on_create = function(self)
        self.state.time = 0
        if self.properties.marker_name ~= "" then
            self.state.marker = scene.find(self.properties.marker_name)
            assert(self.state.marker:is_valid(), "marker_name must identify a unique existing node")
        end
        animate(self)
    end,
    on_update = function(self, dt)
        self.state.time = self.state.time + dt
        animate(self)
    end
}
