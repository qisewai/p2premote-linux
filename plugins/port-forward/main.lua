if p2p.session.role() == "viewer" then
    p2p.ui.add_menu({
        menu = "tools", label = "端口转发…", order = 20,
        on_click = p2p.port_forward.open
    })
end
