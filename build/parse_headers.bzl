"""Aspect exposing only the header parsing outputs of the targets it is applied to.

Request the `parsed_headers` output group to run CppCompileHeader actions (plus whatever generates
their inputs) without compiling or linking anything else. The aspect does not propagate, so only
headers owned by the requested targets are parsed, and --process_headers_in_dependencies is not
needed. That flag pulls in every dependency's headers through the transitive `_validation` output
group, which would force us to fix header parsing in dependencies.
"""

def _parse_headers_aspect_impl(target, ctx):
    parsed = [
        output
        for action in target.actions
        if action.mnemonic == "CppCompileHeader"
        for output in action.outputs.to_list()
    ]
    return [OutputGroupInfo(parsed_headers = depset(parsed))]

parse_headers_aspect = aspect(implementation = _parse_headers_aspect_impl)
