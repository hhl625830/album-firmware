"""search — 语义检索的向量化服务包（内部口，只由 backend 调用）。

业务侧的检索/排序/归属校验都在 backend：这里只做「文本 → 512 维向量」，
经 model_gateway 的 embedding 分支出网（超时/重试/熔断/计量）。
"""
