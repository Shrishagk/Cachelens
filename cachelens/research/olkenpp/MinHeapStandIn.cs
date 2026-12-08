// Stand-in for the one third-party type the class uses (package feed not reachable here).
namespace MoreComplexDataStructures;
public class MinHeap<T> where T : IComparable<T> {
    private readonly PriorityQueue<T, T> _q = new();
    public int Count => _q.Count;
    public void Insert(T x) => _q.Enqueue(x, x);
    public T Peek() => _q.Peek();
    public T ExtractMin() => _q.Dequeue();
}
