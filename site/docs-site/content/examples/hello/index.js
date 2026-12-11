export default {
  async fetch(request, env) {
    return new Response("Hello from workerd! url=" + request.url, {
      status: 200,
    });
  },
};
