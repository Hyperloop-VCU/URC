idf_component_register(SRCS "main.cpp"
                            "cdr_writer.cpp"
                            "message_schema.cpp"
                            "profile.cpp"
                        INCLUDE_DIRS "." "../../common"
                        EMBED_TXTFILES "../profiles/turtle.json")
