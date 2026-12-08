from workers import WorkerEntrypoint


class Default(WorkerEntrypoint):
    def test(self):
        assert hasattr(self.env, "secret")
        assert self.env.secret == "thisisasecret"
