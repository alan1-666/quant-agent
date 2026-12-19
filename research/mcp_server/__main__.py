from research.mcp_server.server import Config, create_server

create_server(Config.from_env()).run()
